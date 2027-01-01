#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <optional>
#include <string>
#include <utility>

#include "helpers/aes128.h"
#include "helpers/lzx.h"
#include "helpers/no_crash_dump.h"
#include "helpers/rc4.h"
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
    {
        const std::lock_guard held(executables_lock);
        executables_kernel_made = false, executables_kernel.clear();
    }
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
    xenos_gpu.cp.flash_programs = [this] { return flash_programs(); };
    xenos_gpu.cp.executable_image = [this](std::span<const u8> xex, std::span<const u8> hypervisor, bool &again) { return executable_image(xex, hypervisor, again); };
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

// The names in the flash's file system, by its newest table (flash_file).
std::vector<std::string> flash_names(std::span<const u8> flash) {
    constexpr size_t BLOCK = 0x4000;
    std::vector<std::string> newest;
    for (size_t b = 0; (b + 1) * BLOCK <= flash.size(); ++b) {
        const u8 *table = &flash[b * BLOCK];
        std::vector<std::string> names;
        bool of_files = false;
        for (u32 i = 0; i < 256; ++i) {
            const u8 *e = table + (i / 16 * 2 + 1) * 0x200 + i % 16 * 32;
            of_files |= !std::memcmp(e, "xam.xex", 8) && be32(e + 24) < flash.size();
            const size_t length = strnlen(reinterpret_cast<const char *>(e), 22);
            if (length && std::all_of(e, e + length, [](u8 c) { return c > 0x20 && c < 0x7f; })) names.emplace_back(reinterpret_cast<const char *>(e), length);
        }
        if (of_files) newest = std::move(names);
    }
    return newest;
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

// An executable (XEX2) by its header: where its data begins, its security block and its format block, the image's bytes, and
// how the data is kept: encrypted or not; as it is (0), its bytes with the runs of zeros between them left out (1), or in LZX (2).
struct xex_head {
    u32 data, security, format, bytes;
    u16 encrypted, packed;
};
std::optional<xex_head> xex_head_of(std::span<const u8> x) {
    if (x.size() < 0x20 || std::memcmp(x.data(), "XEX2", 4)) return {};
    const u32 n = be32(&x[20]);
    if (n > 64 || 24 + 8 * size_t{n} > x.size()) return {};
    u32 format = 0;
    for (u32 i = 0; i < n; ++i)
        if (be32(&x[24 + 8 * i]) == 0x3ff) format = be32(&x[28 + 8 * i]);
    const u32 data = be32(&x[8]), security = be32(&x[16]);
    if (!format || size_t{format} + 36 > x.size() || size_t{security} + 0x160 > x.size() || data > x.size()) return {};
    const xex_head h{data, security, format, be32(&x[security + 4]), be16(&x[format + 4]), be16(&x[format + 6])};
    if (!h.bytes || h.bytes > (256u << 20) || h.encrypted > 1 || h.packed > 2) return {};
    return h;
}

// `bytes` of an executable's data from `at` on, as they are or decrypted with its key: the data is one chain from its start (CBC,
// its first block chained to zeros), so any part of it by itself. Empty where the file ends before them.
file xex_bytes(std::span<const u8> x, const xex_head &h, const aes128::decryptor *key, size_t at, size_t bytes) {
    if (at < h.data || at + bytes > x.size()) return {};
    if (!key) return {x.begin() + static_cast<ptrdiff_t>(at), x.begin() + static_cast<ptrdiff_t>(at + bytes)};
    const size_t first = h.data + ((at - h.data) & ~size_t{15}), end = h.data + ((at + bytes - h.data + 15) & ~size_t{15});
    if (end > x.size()) return {};
    static constexpr u8 ZEROS[16]{};
    file whole(x.begin() + static_cast<ptrdiff_t>(first), x.begin() + static_cast<ptrdiff_t>(end));
    key->chained(whole, first == h.data ? ZEROS : &x[first - 16]);
    return {whole.begin() + static_cast<ptrdiff_t>(at - first), whole.begin() + static_cast<ptrdiff_t>(at - first + bytes)};
}

// An executable's image out of its file. In LZX: blocks, each the next one's bytes and hash and then LZX frames.
file xex_image(std::span<const u8> x, const xex_head &h, const aes128::decryptor *key) {
    file image(h.bytes);
    if (h.packed != 2) {
        // (Not packed: one run of all its bytes.)
        const u32 runs = h.packed ? (be32(&x[h.format]) - 8) / 8 : 1;
        if (h.packed && size_t{h.format} + 8 + 8 * size_t{runs} > x.size()) return {};
        size_t at = h.data, to = 0;
        for (u32 i = 0; i < runs; ++i) {
            const size_t bytes = h.packed ? be32(&x[h.format + 8 + 8 * i]) : std::min<size_t>(h.bytes, x.size() - h.data);
            const size_t zeros = h.packed ? be32(&x[h.format + 12 + 8 * i]) : 0;
            if (to + bytes + zeros > image.size()) return {};
            const file run = xex_bytes(x, h, key, at, bytes);
            if (run.size() != bytes) return {};
            std::copy(run.begin(), run.end(), image.begin() + static_cast<ptrdiff_t>(to));
            at += bytes, to += bytes + zeros;
        }
        return image;
    }
    const u32 window = be32(&x[h.format + 8]);
    if (!std::has_single_bit(window)) return {};
    file packed;
    size_t at = h.data;
    for (u32 block = be32(&x[h.format + 12]); block >= 24;) {
        const file b = xex_bytes(x, h, key, at, block);
        if (b.size() != block) break;
        for (size_t p = 24; p + 2 <= block;) {
            const u32 n = be16(&b[p]);
            if (!n || p + 2 + n > block) break;
            packed.insert(packed.end(), b.begin() + static_cast<ptrdiff_t>(p), b.begin() + static_cast<ptrdiff_t>(p + 2 + n));
            p += 2 + n;
        }
        at += block, block = be32(b.data());
    }
    return lzx(static_cast<u32>(std::countr_zero(window))).unpack(packed, image) ? image : file{};
}

// One block of the cipher out of an executable's data, its `index`th, as xex_bytes chains them, with no copy of the data: for the
// few bytes a key is judged by. (The caller: the block lies in the file.)
void xex_block(std::span<const u8> x, const xex_head &h, const aes128::decryptor &key, size_t index, u8 *out) {
    const u8 *const in = &x[h.data + 16 * index];
    key.block(in, out);
    if (!index) return;
    const u8 *const before = in - 16;
    for (u32 i = 0; i < 16; ++i) out[i] ^= before[i];
}

// Whether `key` is the executable's: its image begins as a program's does (MZ, and PE where that says), or, in LZX, its first block
// hashes to what the header holds for it.
bool xex_opens(std::span<const u8> x, const xex_head &h, const aes128::decryptor &key) {
    if (h.packed != 2) {
        // (Nearly every key fails here, in one block of the cipher.)
        if (size_t{h.data} + 16 > x.size()) return false;
        u8 head[16];
        xex_block(x, h, key, 0, head);
        if (head[0] != 'M' || head[1] != 'Z') return false;
        const file more = xex_bytes(x, h, &key, h.data, 0x40);
        if (more.size() != 0x40) return false;
        const u32 pe = u32{more[0x3c]} | u32{more[0x3d]} << 8 | u32{more[0x3e]} << 16 | u32{more[0x3f]} << 24;
        if (pe > 0x1000) return false;
        const file there = xex_bytes(x, h, &key, h.data + pe, 4);
        return there.size() == 4 && !std::memcmp(there.data(), "PE\0\0", 4);
    }
    const u32 block = be32(&x[h.format + 12]);
    if (block < 26 || block > (64u << 20) || size_t{h.data} + ((size_t{block} + 15) & ~size_t{15}) > x.size()) return false;
    // Most keys fail in two blocks of the cipher: the next block's size, and the first frame's. The rest at the frames: they stand
    // one behind the other up to a size of zero, and a wrong key's sizes run out of the block. (Without that, some 800 of a
    // search's keys had the whole first block decrypted and hashed, 50 KB and more of it. Far Cry 3's 74 executables that no
    // key of the flash's kernel opens: 0.55 to 1.07 s each before, 48 ms now.)
    u8 head[32];
    xex_block(x, h, key, 0, head), xex_block(x, h, key, 1, head + 16);
    if (const u32 next = be32(head), frame = be16(&head[24]); (next && next < 24) || next > (64u << 20) || !frame || frame > 0x8800) return false;
    for (size_t p = 24; p + 2 <= block;) {
        u8 size[32];
        xex_block(x, h, key, p / 16, size);
        if (p % 16 == 15) xex_block(x, h, key, p / 16 + 1, size + 16);
        const u32 frame = be16(&size[p % 16]);
        if (!frame) break;
        if (p + 2 + frame > block) return false;
        p += 2 + frame;
    }
    const file whole = xex_bytes(x, h, &key, h.data, block);
    return whole.size() == block && !std::memcmp(sha1::hash(whole).data(), &x[h.format + 16], 20);
}

// The places of `in` from `from` to `end` to try as a key, in the order they are tried: each word's, then each other byte's. Of
// places that hold the same 16 bytes only the first (`seen`: the image's so far): a kernel is zeros and fill for a large part
// (the first 256 KB of one: 74,179 different 16 bytes at its 262,129 places), and a file whose quick test the fill's bytes
// pass had its first block decrypted and hashed for every place of the fill: 162 s for one small file of the dashboard update
// that a game's disc carries (Batman: Arkham City's, on a Steam Deck).
struct key_bytes {
    u64 first, second;
    bool operator==(const key_bytes &) const = default;
};
struct key_bytes_hash {
    size_t operator()(const key_bytes &k) const { return static_cast<size_t>((k.first * 0x9e3779b97f4a7c15ull) ^ (k.second * 0xc2b2ae3d27d4eb4full) ^ (k.second >> 29)); }
};
using key_set = std::unordered_set<key_bytes, key_bytes_hash>;
std::vector<u32> key_places(std::span<const u8> in, size_t from, size_t end, key_set &seen) {
    std::vector<u32> places;
    for (const size_t step : {size_t{4}, size_t{1}})
        for (size_t at = from; at + 16 <= end; at += step) {
            key_bytes k;
            std::memcpy(&k, &in[at], 16);
            if (seen.insert(k).second) places.push_back(static_cast<u32>(at));
        }
    return places;
}
} // namespace

// An executable's image as the console loads it, for the renderer to look through before the game runs: games keep shader
// programs in theirs. Its data is encrypted with a key of its own, which its header holds encrypted with one that the console's
// hypervisor has. That one is not written here: the bytes at each place of the console's own kernel are tried as it until one opens
// the file (xex_opens), and it is kept in memory alone, for the next file. Two kernels: the one in the flash, as the console was
// made with it, which opens the flash's executables; and `hypervisor`, RAM's first 256 KB once the machine's kernel runs (empty
// before), what the console's updates made of it, which opens a game's (a console at 17559: the key for those is in no byte of
// the flash's kernel). `again`: the file is one that a later call with `hypervisor` may open.
std::vector<u8> core::executable_image(std::span<const u8> xex, std::span<const u8> hypervisor, bool &again) const {
    again = false;
    const auto h = xex_head_of(xex);
    if (!h) return {};
    if (!h->encrypted) return xex_image(xex, *h, nullptr);
    const std::lock_guard held(executables_lock);
    if (!firmware_ready) return {};
    const u8 *own = &xex[h->security + 0x150];
    const auto opened = [&](const u8 *with) -> std::optional<aes128::decryptor> {
        u8 key[16];
        aes128::decryptor(with).block(own, key);
        const aes128::decryptor d(key);
        if (!xex_opens(xex, *h, d)) return {};
        return d;
    };
    for (const auto &known : executables_keys)
        if (const auto d = opened(known.data())) return xex_image(xex, *h, &*d);
    const auto start = std::chrono::steady_clock::now();
    const auto tried = [&](std::span<const u8> in, const std::vector<u32> &places) -> std::optional<aes128::decryptor> {
        for (const u32 at : places)
            if (auto d = opened(&in[at])) {
                std::copy_n(&in[at], 16, executables_keys.emplace_back().begin());
                return d;
            }
        return {};
    };
    std::optional<aes128::decryptor> d;
    const char *where = nullptr;
    size_t searched = 0; // the different 16 bytes of the image the key was found in
    // The flash's kernel once for a file (by its own key's bytes). The hypervisor is its first 256 KB: there at each word and then
    // at each byte; while no key is known, the rest likewise. The kernel and its places (key_places) are made once.
    u64 file_id = 0xcbf29ce484222325ull;
    for (u32 i = 0; i < 16; ++i) file_id = (file_id ^ own[i]) * 0x100000001b3ull;
    if (executables_tried.insert(file_id).second) {
        if (!std::exchange(executables_kernel_made, true)) {
            file cpu_key(16);
            for (u32 i = 0; i < 16; ++i) cpu_key[i] = static_cast<u8>(fuses[i < 8 ? 3 : 5] >> (56 - 8 * (i % 8)));
            executables_kernel = flash_kernel(nand, key_1bl, cpu_key);
            key_set seen;
            executables_places[0] = key_places(executables_kernel, 0, std::min<size_t>(executables_kernel.size(), 0x40000), seen);
            executables_places[1].clear();
        }
        const bool none = executables_keys.empty();
        d = tried(executables_kernel, executables_places[0]), searched = executables_places[0].size();
        if (!d && none && executables_kernel.size() > 0x40000) {
            if (key_set seen; executables_places[1].empty()) executables_places[1] = key_places(executables_kernel, 0x40000, executables_kernel.size(), seen);
            d = tried(executables_kernel, executables_places[1]), searched += executables_places[1].size();
        }
        if (d) where = "the kernel in its flash";
    }
    if (!d && !hypervisor.empty()) {
        // (The hypervisor in memory changes while the console starts: its places by what it holds.)
        u64 holds = 0xcbf29ce484222325ull;
        for (size_t i = 0; i + 8 <= hypervisor.size(); i += 8) {
            u64 word;
            std::memcpy(&word, &hypervisor[i], 8);
            holds = (holds ^ word) * 0x100000001b3ull;
        }
        if (executables_running_places.empty() || holds != executables_running_holds) {
            key_set seen;
            executables_running_places = key_places(hypervisor, 0, hypervisor.size(), seen);
            executables_running_holds = holds;
        }
        d = tried(hypervisor, executables_running_places), searched = executables_running_places.size();
        if (d) where = "its hypervisor in memory";
    }
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    if (!d) {
        again = hypervisor.empty();
        if (!again && ++executables_key_misses <= 8)
            std::fprintf(stderr, "[xbox360] an executable is not read: no key of the console's kernel opens it (%s, an image of %u KB; %.0f ms)\n",
                         h->packed == 2 ? "LZX" : h->packed ? "its bytes with zero runs left out" : "its bytes", h->bytes >> 10, ms);
        return {};
    }
    std::fprintf(stderr, "[xbox360] executables are read with a key of the console's own, from %s (found in %.0f ms, among the %zu different 16 bytes there)\n", where, ms, searched);
    return xex_image(xex, *h, &*d);
}

// The shader programs in the executables of the console's flash (its dashboard's and its libraries'), as executable_image gives
// each: a second or so, so not as the renderer attaches.
std::vector<XENOS::found_program> core::flash_programs() const {
    std::vector<XENOS::found_program> found;
    if (!firmware_ready) return found;
    const auto start = std::chrono::steady_clock::now();
    u32 files = 0;
    for (const std::string &name : flash_names(nand)) {
        if (name.size() < 4 || name.compare(name.size() - 4, 4, ".xex") || name == "bootanim.xex") continue; // (that one: own_programs)
        bool again = false;
        const file image = executable_image(flash_file(nand, name.c_str()), {}, again);
        if (image.empty()) continue;
        XENOS::shader_scan().look_through(image, found);
        ++files;
    }
    std::fprintf(stderr, "[xbox360] %zu shader programs in %u executables of the console's flash, in %.0f ms\n", found.size(), files,
                 std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
    return found;
}

std::vector<XENOS::found_program> core::own_programs() const {
    std::vector<XENOS::found_program> found;
    if (!firmware_ready) return found;
    const auto start = std::chrono::steady_clock::now();
    file cpu_key(16);
    for (u32 i = 0; i < 16; ++i) cpu_key[i] = static_cast<u8>(fuses[i < 8 ? 3 : 5] >> (56 - 8 * (i % 8)));
    const file animation_file = flash_file(nand, "bootanim.xex"), kernel = flash_kernel(nand, key_1bl, cpu_key);
    const auto animation_head = xex_head_of(animation_file);
    const file animation = animation_head && !animation_head->encrypted ? xex_image(animation_file, *animation_head, nullptr) : file{};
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
