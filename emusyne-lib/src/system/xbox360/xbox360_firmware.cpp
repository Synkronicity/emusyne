#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstdio>
#include <cstring>

#include "helpers/lzx.h"
#include "helpers/no_crash_dump.h"
#include "helpers/report_unmodelled.h"
#include "helpers/sha1.h"
#include "xbox360_bus.h"
#include "xenos_draw.h"
#include "xenos_shader_scan.h"

namespace XBOX360 {
namespace {

u16 be16(const u8 *p) { return static_cast<u16>((p[0] << 8) | p[1]); }
u32 be32(const u8 *p) { return (u32(p[0]) << 24) | (u32(p[1]) << 16) | (u32(p[2]) << 8) | p[3]; }
u64 be64(const u8 *p) { return (u64(be32(p)) << 32) | be32(p + 4); }

void rc4(std::span<const u8> key, std::span<u8> data) {
    std::array<u8, 256> s{};
    for (u32 i = 0; i < 256; ++i) s[i] = static_cast<u8>(i);
    for (u32 i = 0, j = 0; i < 256; ++i) {
        j = (j + s[i] + key[i % key.size()]) & 0xff;
        std::swap(s[i], s[j]);
    }
    for (u32 n = 0, i = 0, j = 0; n < data.size(); ++n) {
        i = (i + 1) & 0xff;
        j = (j + s[i]) & 0xff;
        std::swap(s[i], s[j]);
        data[n] ^= s[(s[i] + s[j]) & 0xff];
    }
}

// The flash's page check (libxenon's sfcx_calcecc): 26 bits over the 512 data bytes, the first 12
// spare bytes and the low six bits of the 13th, each byte inverted, least significant bit first.
constexpr u32 ECC_POLY = 0x6954559;
constexpr std::array<u32, 256> ecc_table = [] {
    std::array<u32, 256> t{};
    for (u32 v = 0; v < 256; ++v) {
        u32 x = v;
        for (u32 bit = 0; bit < 8; ++bit) x = (x & 1) ? ((x ^ ECC_POLY) >> 1) : (x >> 1);
        t[v] = x;
    }
    return t;
}();
} // namespace

namespace {
// The 26-bit check over a 0x210-byte page's data, spare bytes 0-11 and the low six bits of byte 12.
u32 page_ecc(const u8 *page) {
    const u8 *spare = page + 0x200;
    u32 crc = 0;
    for (u32 i = 0; i < 0x200 + 12; ++i) crc = ecc_table[(crc ^ static_cast<u8>(~page[i])) & 0xff] ^ (crc >> 8);
    u32 v = static_cast<u8>(~spare[12]);
    for (u32 bit = 0; bit < 6; ++bit) {
        crc ^= v & 1;
        v >>= 1;
        if (crc & 1) crc ^= ECC_POLY;
        crc >>= 1;
    }
    return ~crc & 0x3ffffff;
}
}

// A 0x210-byte page's ECC (spare bytes 12-15) checks against its data and spare bytes 0-11.
bool page_ecc_ok(const u8 *page) {
    const u8 *spare = page + 0x200;
    const u32 value = page_ecc(page);
    return ((spare[12] & 0xc0) == ((value << 6) & 0xc0)) && spare[13] == ((value >> 2) & 0xff) &&
           spare[14] == ((value >> 10) & 0xff) && spare[15] == ((value >> 18) & 0xff);
}

void page_ecc_set(u8 *page) {
    u8 *spare = page + 0x200;
    const u32 value = page_ecc(page);
    spare[12] = static_cast<u8>((spare[12] & 0x3f) | ((value << 6) & 0xc0));
    spare[13] = static_cast<u8>(value >> 2);
    spare[14] = static_cast<u8>(value >> 10);
    spare[15] = static_cast<u8>(value >> 18);
}

// The kernel a flash boots: its newest update loader's build (CF, which with CG patches the base
// kernel up to its version), else its base kernel's (CE). A bootloader's header: its name ("CB" to
// "CG"), build, QFE and flags (u16 each), entry and size (u32 each), big-endian, 16-byte aligned;
// the loaders and the update's slots lie in the flash's first 2 MB (a 17559 console's CF at 0x6C000;
// a 1888 one has no CF).
static u32 flash_kernel_build(const std::vector<u8> &flash) {
    u32 base = 0, update = 0;
    for (size_t at = 0; at + 16 <= flash.size() && at < (2u << 20); at += 16) {
        const u16 name = be16(&flash[at]);
        if (name != 0x4345 && name != 0x4346) continue; // "CE", "CF"
        const u32 build = be16(&flash[at + 2]), entry = be32(&flash[at + 8]), size = be32(&flash[at + 12]);
        if (size < 0x100 || size > 0x200000 || entry >= size || (entry & 3) || build < 1000 || build > 30000) continue;
        u32 &kept = name == 0x4346 ? update : base;
        kept = std::max(kept, build);
    }
    return update ? update : base;
}

// A dump with its spare bytes (0x210 a page, the first page's check matching) or the logical bytes
// alone. Remapped bad blocks are read in file order.
bool core::load_firmware(std::span<const u8> nand_file, std::span<const u8> fuse_file, std::span<const u8> key) {
    firmware_ready = false;
    jsm::no_crash_dump(); // the console's keys are in this process from here on
    if (key.size() != key_1bl.size()) {
        std::fprintf(stderr, "[xbox360] key_1bl.bin is %zu bytes, not 16\n", key.size());
        return false;
    }
    if (fuse_file.size() != FUSE_LINES * 8) {
        std::fprintf(stderr, "[xbox360] fuses.bin is %zu bytes, not %u (twelve big-endian lines)\n",
                     fuse_file.size(), FUSE_LINES * 8);
        return false;
    }
    std::vector<u8> logical, physical;
    if (nand_file.size() >= 0x210 && nand_file.size() % 0x210 == 0 && page_ecc_ok(nand_file.data())) {
        physical.assign(nand_file.begin(), nand_file.end());
        for (size_t at = 0; at < nand_file.size(); at += 0x210)
            logical.insert(logical.end(), nand_file.begin() + at, nand_file.begin() + at + 0x200);
    } else if (!nand_file.empty() && nand_file.size() % 0x200 == 0) {
        logical.assign(nand_file.begin(), nand_file.end());
    } else {
        std::fprintf(stderr, "[xbox360] nand.bin (%zu bytes) is neither whole 0x210-byte pages with their "
                     "spare bytes nor whole 0x200-byte pages\n", nand_file.size());
        return false;
    }
    if (logical.size() > NAND_WINDOW) {
        std::fprintf(stderr, "[xbox360] nand.bin holds %zu logical bytes; the window is %llu\n", logical.size(),
                     static_cast<unsigned long long>(NAND_WINDOW));
        return false;
    }
    if (be16(logical.data()) != 0xff4f) {
        std::fprintf(stderr, "[xbox360] nand.bin has no flash header (0xFF4F at 0)\n");
        return false;
    }
    // A 16 MB flash at least; an image that holds less (a boot image) is followed by erased bytes.
    logical.resize(std::max<size_t>(logical.size(), 16u << 20), 0xff);
    // Erased pages read 0xFF in their spare bytes too.
    if (!physical.empty()) physical.resize(logical.size() / 0x200 * 0x210, 0xff);
    nand = std::move(logical);
    nand_physical = std::move(physical);
    kernel_build = flash_kernel_build(nand);
    for (u32 n = 0; n < FUSE_LINES; ++n) fuses[n] = be64(fuse_file.data() + n * 8);
    std::copy(key.begin(), key.end(), key_1bl.begin());
    firmware_ready = true;
    xenos_gpu.cp.own_programs = [this] { return own_programs(); };
    reset();
    return true;
}

void core::load_BIOS(multi_file_set &files) {
    std::span<const u8> nand_file, fuse_file, key;
    for (auto &file : files.files) {
        const auto bytes = std::span(static_cast<const u8 *>(file.buf.ptr), file.buf.size);
        if (!std::strcmp(file.name, "nand.bin")) nand_file = bytes;
        else if (!std::strcmp(file.name, "fuses.bin")) fuse_file = bytes;
        else if (!std::strcmp(file.name, "key_1bl.bin")) key = bytes;
        else if (!std::strcmp(file.name, "1bl.bin")) {
            if (bytes.size() > ROM_WINDOW)
                std::fprintf(stderr, "[xbox360] 1bl.bin is %zu bytes, more than the boot ROM's %llu KB window: not used\n",
                             bytes.size(), static_cast<unsigned long long>(ROM_WINDOW >> 10));
            else rom_image.assign(bytes.begin(), bytes.end());
        } else if (!std::strcmp(file.name, "pubkey_1bl.bin")) {
            if (bytes.size() != ROM_PUBKEY_BYTES)
                std::fprintf(stderr, "[xbox360] pubkey_1bl.bin is %zu bytes, not %u: not used\n", bytes.size(),
                             ROM_PUBKEY_BYTES);
            else rom_pubkey.assign(bytes.begin(), bytes.end());
        }
    }
    load_firmware(nand_file, fuse_file, key);
    build_rom();
}

// The boot ROM's bytes as far as they are known. With an image, all of it. Without one, only what
// CD reads (Microsoft's CD 8192, to check CF): a 32-bit offset at 0xFC, the RSA public key there
// (pubkey_1bl.bin) and the 1BL key 0x148 past it; and CB's signature salt 0x158 past it (below).
// Where the real ROM keeps them is not known, so the stand-in's offset is a choice; every other byte
// is unknown and a read of it stops.
void core::build_rom() {
    rom.clear();
    rom_known.clear();
    if (!rom_image.empty()) {
        rom = rom_image;
        rom_known.push_back({0, static_cast<u32>(rom.size())});
        return;
    }
    if (rom_pubkey.empty()) return;
    // After the 1BL key, 0x158 past the offset, the 10-byte salt of CB's signature. The 5766
    // hypervisor (Halo 3's system update) reads it there at its start (HV 0x175B4) to check CB's
    // signature again; its value is inferred from the signature: the console's CB 1888 verifies under
    // pubkey_1bl.bin with "XBOX_ROM_B" (RotSumSha of CB[0:0x10] and CB[0x140:], the signature at
    // 0x40) and with no other XBOX_ROM_ salt tried.
    static constexpr char CB_SALT[10] = {'X', 'B', 'O', 'X', '_', 'R', 'O', 'M', '_', 'B'};
    rom.assign(ROM_STAND_IN_KEY + 0x158 + sizeof CB_SALT, 0);
    for (u32 i = 0; i < 4; ++i) rom[0xfc + i] = static_cast<u8>(ROM_STAND_IN_KEY >> (24 - 8 * i));
    std::copy(rom_pubkey.begin(), rom_pubkey.end(), rom.begin() + ROM_STAND_IN_KEY);
    std::copy(key_1bl.begin(), key_1bl.end(), rom.begin() + ROM_STAND_IN_KEY + 0x148);
    std::copy(std::begin(CB_SALT), std::end(CB_SALT), rom.begin() + ROM_STAND_IN_KEY + 0x158);
    rom_known = {{0xfc, 0x100},
                 {ROM_STAND_IN_KEY, ROM_STAND_IN_KEY + ROM_PUBKEY_BYTES},
                 {ROM_STAND_IN_KEY + 0x148, ROM_STAND_IN_KEY + 0x158 + static_cast<u32>(sizeof CB_SALT)}};
}

// In place of the boot ROM, its steps after the CPU starts (Free60's 1BL pseudocode, version 0x583):
// read the second stage's flash offset from the header, check the stage's header, copy it to the
// ROM's RAM, decrypt it with a key made from the 1BL key and its salt, then jump to it with the
// registers the ROM leaves. The RSA signature test is the step left out, so a stage is not refused
// for its signature; the stand-in panics where the ROM's header tests do.
bool core::boot_stand_in() {
    auto panic = [&](u8 code, const char *why) {
        cpu().stop("stand-in boot ROM: panic %02x: %s", code, why);
        return false;
    };
    const u32 cb_offset = be32(nand.data() + 8);
    if ((cb_offset & 0xf) || cb_offset + 0x20 > nand.size()) return panic(0x94, "the second stage's flash offset");
    const u8 *header = nand.data() + cb_offset;
    const u16 magic = be16(header);
    const u32 entry = be32(header + 8), size = be32(header + 0xc);
    if ((magic & 0xfff) != 0x342 || size < 0x264 || size - 0x264 > 0xbd9c || (entry & 3) || entry < 0x264 ||
        entry >= (size & ~3u) || cb_offset + size > nand.size())
        return panic(0x95, "the second stage's header");
    const u32 padded = (size + 0xf) & ~0xfu;
    if (padded >= SRAM_SIZE) return panic(0x98, "the second stage's size");

    std::copy(header, header + padded, sram.begin());
    const sha1::digest digest = sha1::hmac(key_1bl, std::span<const u8>(sram.data() + 0x10, 0x10));
    std::copy(digest.begin(), digest.begin() + 0x10, sram.begin() + 0x10);
    rc4(std::span<const u8>(sram.data() + 0x10, 0x10), std::span<u8>(sram.data() + 0x20, padded - 0x20));

    // CB_Jump: r27-r30 from 0x20-0x3F, then 0x20-0x13F and everything after the stage cleared.
    for (u32 i = 0; i < 4; ++i) cpu().regs.gpr[27 + i] = be64(sram.data() + 0x20 + i * 8);
    std::fill(sram.begin() + 0x20, sram.begin() + 0x140, 0);
    std::fill(sram.begin() + padded, sram.end(), 0);
    for (u32 r = 0; r <= 26; ++r) cpu().regs.gpr[r] = 0;
    // The flash offset of the next stage.
    cpu().regs.gpr[31] = cb_offset + padded;
    // "Sets up tlb page" (Free60's 1BL pseudocode): one TLB entry maps BOOT_PAGE_EA to the boot ROM's
    // RAM, loaded the way CB loads its own. The page sizes are inferred from CB and CD, which write
    // their entries at the classes the PPE's hash gives an L=1, LP=0 page of 64 KB and an LP=1
    // page of 16 MB (HID6 LB = 10 00). The entry's flags (R, C, M, read-write) are a choice.
    report_unmodelled("xbox360 stand-in boot ROM",
                      "HID6's page sizes and the boot page's TLB entry, as inferred from CB and CD");
    // One HID6 for the chip (see mapping_changed).
    hid6_seen = (cpu().shared->hid[6] & ~(0xfull << 44)) | (0b1000ull << 44);
    for (auto &c : cores) c.hid[6] = hid6_seen;
    cpu().write_spr(947, 0x208);                   // class 0x20, way 0
    cpu().write_spr(949, SRAM_BASE | 0x192);       // R, C, M, PP 10
    cpu().write_spr(948, (BOOT_PAGE_EA >> 23 << 7) | 0x5); // EA 36:40, L, V; VSID 0
    // SLB entry 0: ESID 0 to VSID 0, in 64 KB pages (L=1, LP=0). Cell invalidates every SLB entry at
    // power-on (Handbook 4.2.5.3), yet CD turns on DR and stores to segment 0, which only VSID 0
    // entries of 64 KB map, with nothing in CB or CD writing that entry: the boot ROM or the Xenon's
    // reset state must. Which of the two is not known.
    report_unmodelled("xbox360 stand-in boot ROM",
                      "SLB entry 0 (segment 0 to VSID 0, 64 KB pages), as inferred from CD: no code seen writes it");
    cpu().regs.slb[0] = {0x08000000ull, 0x100ull}; // ESID 0, V; VSID 0, L
    if (rom_image.empty() && !rom.empty())
        report_unmodelled("xbox360 stand-in boot ROM",
                          "its contents: only the offset at 0xFC, the RSA public key and the 1BL key, at an offset chosen here");
    cpu().regs.pc = BOOT_PAGE_EA + (entry & 0xffff);
    std::fprintf(stderr, "[xbox360] stand-in boot ROM: %c%c build %u from flash %#x, entry %#x (its RSA signature is not checked)\n", header[0],
                 header[1], be16(header + 2), cb_offset, entry);
    return true;
}

// The console's own shader programs, out of its flash, for the renderer to build before the machine starts: the boot animation is
// drawn with them from its first picture on. None is kept here, nor its words: where they are, how that is unpacked, and for those
// that stand in no container what they hash to.
namespace {
using file = std::vector<u8>;

file stage_key(std::span<const u8> key, std::span<const u8> salt) {
    const sha1::digest d = sha1::hmac(key, salt);
    return {d.begin(), d.begin() + 16};
}

// The kernel as the flash was made with it (stage CE), unpacked. Each stage lies behind the last, encrypted with RC4 by a key made of
// the last one's and the salt at its 10h; the second of two CB stages takes the processor's key too, and the head of the first
// without its flags. CE holds blocks of one LZX stream from 30h on, each behind its bytes packed and unpacked (u16 each).
file flash_kernel(std::span<const u8> flash, std::span<const u8> key_1bl, std::span<const u8> cpu_key) {
    const size_t first = be32(&flash[8]);
    file key(key_1bl.begin(), key_1bl.end());
    size_t at = first;
    for (u32 stage = 0; stage < 5 && at + 0x30 < flash.size(); ++stage) {
        const u32 name = be16(&flash[at]) & 0xfff, size = be32(&flash[at + 12]), padded = (size + 15) & ~15u;
        if (size < 0x100 || size > 0x200000 || at + padded > flash.size()) return {};
        file d(flash.begin() + static_cast<ptrdiff_t>(at), flash.begin() + static_cast<ptrdiff_t>(at + padded)), salt(d.begin() + 0x10, d.begin() + 0x20);
        if (stage && name == 0x342) {
            salt.insert(salt.end(), cpu_key.begin(), cpu_key.end());
            salt.insert(salt.end(), flash.begin() + static_cast<ptrdiff_t>(first), flash.begin() + static_cast<ptrdiff_t>(first + 16));
            salt[salt.size() - 10] = salt[salt.size() - 9] = 0;
        }
        key = stage_key(key, salt);
        rc4(key, std::span(d).subspan(0x20));
        if (name == 0x345) {
            file packed;
            size_t whole = 0;
            for (size_t p = 0x30; p + 4 <= size;) {
                const u32 bytes = be16(&d[p]), out = be16(&d[p + 2]);
                if (!bytes || !out || out > 0x8000 || p + 4 + bytes > d.size()) break;
                packed.insert(packed.end(), {0xff, d[p + 2], d[p + 3], d[p], d[p + 1]});
                packed.insert(packed.end(), d.begin() + static_cast<ptrdiff_t>(p + 4), d.begin() + static_cast<ptrdiff_t>(p + 4 + bytes));
                p += 4 + bytes, whole += out;
            }
            file kernel(whole);
            return whole && lzx(17).unpack(packed, kernel) ? kernel : file{};
        }
        at += padded;
    }
    return {};
}

// A file of the flash's file system, by its newest table: a 16 KB block, a page of the blocks' chain and a page of names by turns.
file flash_file(std::span<const u8> flash, const char *name) {
    constexpr size_t BLOCK = 0x4000;
    file newest;
    for (size_t b = 0; (b + 1) * BLOCK <= flash.size(); ++b) {
        const u8 *table = &flash[b * BLOCK], *entry = nullptr;
        bool of_files = false;
        for (u32 i = 0; i < 256; ++i) {
            const u8 *e = table + (i / 16 * 2 + 1) * 0x200 + i % 16 * 32;
            of_files |= !std::memcmp(e, "xam.xex", 8) && be32(e + 24) < flash.size();
            if (!std::strncmp(reinterpret_cast<const char *>(e), name, 22)) entry = e;
        }
        if (!of_files || !entry || be32(entry + 24) > flash.size()) continue;
        const u32 size = be32(entry + 24);
        file out;
        for (u32 at = be16(entry + 22); out.size() < size && at < 0x1000 && (at + 1) * BLOCK <= flash.size(); at = be16(table + at / 256 * 0x400 + at % 256 * 2) & 0x7fff)
            out.insert(out.end(), flash.begin() + static_cast<ptrdiff_t>(at * BLOCK), flash.begin() + static_cast<ptrdiff_t>((at + 1) * BLOCK));
        if (out.size() >= size) out.resize(size), newest = std::move(out);
    }
    return newest;
}

// A program's image out of its XEX, where that is packed and not encrypted, as the boot animation's: blocks, each the next one's bytes
// and hash and then LZX frames.
file xex_image(const file &x) {
    if (x.size() < 0x20 || std::memcmp(x.data(), "XEX2", 4)) return {};
    u32 format = 0;
    for (u32 i = 0, n = be32(&x[20]); i < n && 32 + 8 * i <= x.size(); ++i)
        if (be32(&x[24 + 8 * i]) == 0x3ff) format = be32(&x[28 + 8 * i]);
    const u32 security = be32(&x[16]);
    if (!format || format + 16 > x.size() || security + 8 > x.size() || be16(&x[format + 4]) || be16(&x[format + 6]) != 2) return {};
    const u32 bytes = be32(&x[security + 4]), window = be32(&x[format + 8]);
    if (bytes > (64u << 20) || !std::has_single_bit(window)) return {};
    file packed, image(bytes);
    size_t at = be32(&x[8]);
    for (u32 block = be32(&x[format + 12]); block >= 24 && at + block <= x.size();) {
        const u32 next = be32(&x[at]);
        for (size_t p = at + 24; p + 2 <= at + block;) {
            const u32 n = be16(&x[p]);
            if (!n || p + 2 + n > at + block) break;
            packed.insert(packed.end(), x.begin() + static_cast<ptrdiff_t>(p), x.begin() + static_cast<ptrdiff_t>(p + 2 + n));
            p += 2 + n;
        }
        at += block, block = next;
    }
    return lzx(static_cast<u32>(std::countr_zero(window))).unpack(packed, image) ? image : file{};
}
} // namespace

std::vector<XENOS::found_program> core::own_programs() const {
    std::vector<XENOS::found_program> found;
    if (!firmware_ready) return found;
    const auto start = std::chrono::steady_clock::now();
    file cpu_key(16);
    for (u32 i = 0; i < 16; ++i) cpu_key[i] = static_cast<u8>(fuses[i < 8 ? 3 : 5] >> (56 - 8 * (i % 8)));
    const file animation = xex_image(flash_file(nand, "bootanim.xex")), kernel = flash_kernel(nand, key_1bl, cpu_key);
    XENOS::shader_scan().look_through(animation, found);
    // The kernel's, by their hash and words: it draws the first pictures, and holds them bare.
    struct bare { u64 hash; u32 words; };
    static constexpr bare KERNELS[] = {{0x60be95b4923f4562ull, 12}, {0x09619c069159e3afull, 81}, {0x1d55f17d8f78efacull, 9}};
    for (const bare &b : KERNELS)
        for (const file *in : {&kernel, &animation}) {
            std::vector<u32> words(b.words);
            size_t at = 0;
            const auto here = [&] {
                for (u32 i = 0; i < b.words; ++i) words[i] = be32(&(*in)[at + 4 * i]);
                return XENOS::shader_hash(true, words) == b.hash;
            };
            while (at + 4 * b.words <= in->size() && !here()) at += 4;
            if (at + 4 * b.words > in->size()) continue;
            found.push_back({true, std::move(words)});
            break;
        }
    std::fprintf(stderr, "[xbox360] %zu shader programs of the console's own, from its flash (its kernel %zu KB, the boot animation %zu KB) in %.0f ms\n", found.size(),
                 kernel.size() >> 10, animation.size() >> 10, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
    return found;
}

} // namespace XBOX360
