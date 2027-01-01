// A console built from a J-Runner with Extras package: a flash image, fuses and keys, as xeBuild makes them.
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <map>
#include <set>
#include <span>

#include "helpers/rc4.h"
#include "helpers/sha1.h"
#include "nanosha256.h"
#include "xbox360_setup.h"
#include "xbox360_sfcx.h"

namespace XBOX360::setup {

#include "setup/numbers.inc" // big-endian fields, hashes; numbers of any length, primes, an RSA key from a seed

#include "setup/keyvault.inc" // the keyvault: its layout, the key pair in it, how it is encrypted; the boot loaders' pairing

#include "setup/flash.inc" // the flash image: pages with their spare bytes, the file system, JTAG's parts

#include "setup/package.inc" // the package's files and their hashes, its options, the system update's files

bytes keyvault(u64 seed) {
    python_random rng(seed);
    bytes kv(KV_BYTES);
    const auto fill = [&](u32 offset, u32 size) {
        for (u32 i = 0; i < size; ++i) kv[offset + i] = static_cast<u8>(1 + rng.below(255));
    };
    for (const kv_span &key : KV_PROVISIONED_HEAD) fill(key.offset, key.size);
    for (u32 n = 0; n < 23; ++n) fill(0x128 + 16 * n, 16);
    for (const kv_span &key : KV_PROVISIONED_TAIL) fill(key.offset, key.size);
    rng.fill(&kv[0x10], 8); // the confounder
    kv[0x18] = 0;           // manufacturing mode: off
    for (const u32 serial : {KV_CONSOLE_SERIAL, KV_MOBO_SERIAL})
        for (u32 i = 0; i < 12; ++i) kv[serial + i] = static_cast<u8>('0' + rng.below(10));
    put16(&kv[KV_REGION], KV_REGION_NORTH_AMERICA);
    const big modulus = rsa_private(rng, 1024, &kv[KV_CONSOLE_KEY]);
    rsa_private(rng, 2048, &kv[KV_XEIKA_KEY]);
    rsa_private(rng, 1024, &kv[KV_CARDEA_KEY]);
    // The console certificate (Free60's layout): its size, the console's ID, part number,
    // privileges, type (2, retail), manufacturing date, the console key's public half, and a
    // signature of random bytes, as only Microsoft could make one.
    u8 *cert = &kv[KV_CONSOLE_CERT];
    std::memset(cert, 0, 0x1a8);
    put16(cert, 0x1a8);
    rng.fill(cert + 2, 5);
    std::memcpy(cert + 7, "X800001-001", 11);
    put32(cert + 0x18, 2);
    std::memcpy(cert + 0x1c, "11-22-05", 8);
    put32(cert + 0x24, RSA_EXPONENT);
    put_bn(cert + 0x28, modulus, 16);
    for (u32 i = 0; i < 256; ++i) cert[0xa8 + i] = static_cast<u8>(1 + rng.below(255));
    return kv;
}

std::string build(const package_reader &package, u64 seed, console_files &out, bool unknown_files) {
    std::string problem;
    const auto file = [&](const package_file &wanted) {
        bytes data;
        if (!problem.empty()) return data;
        if (!package(wanted.path, data)) problem = std::string("the package has no ") + wanted.path;
        else if (!unknown_files && sha256_hex(data) != wanted.sha256)
            problem = std::string("the package's ") + wanted.path + " is not the file this was written for";
        return data;
    };
    const bytes cb_launch = file(CB_LAUNCH), cb_a = file(CB_A), cb_b_file = file(CB_B), cd_file = file(CD), jtag = file(JTAG),
                smc_config = file(SMC_CONFIG), update = file(UPDATE);
    std::map<std::string, bytes> patch_bases;
    for (const package_file &base : PATCH_BASES) patch_bases[std::string(base.path).substr(std::strlen("xeBuild/common/"))] = file(base);
    bytes options;
    if (problem.empty() && !package("xeBuild/options.ini", options)) problem = "the package has no xeBuild/options.ini";
    if (!problem.empty()) return problem + ": is it J-Runner with Extras (V3.4.0 r8)?";
    if (!options_key(options, out.key_1bl)) return "the package's xeBuild/options.ini has no 1blkey line";
    if (!unknown_files && sha256_hex(out.key_1bl) != KEY_1BL_SHA256) return "the package's xeBuild/options.ini does not hold the boot ROM's key";
    out.pubkey_1bl.assign(std::begin(ROM_PUBLIC_KEY), std::end(ROM_PUBLIC_KEY));
    const std::span<const u8> key_1bl = out.key_1bl;
    for (const bytes *stage : {&cb_launch, &cb_a, &cb_b_file, &cd_file})
        if (stage->size() < 0x3c0 || stage->size() % 16) return "one of the package's boot loaders is not a boot loader";
    if (smc_config.size() != CONFIG_BLOCKS * SMALL_BLOCK) return "the package's donor SMC config is not four blocks";

    // Fuse line 2 burned as the CBs went in: the launch CB's lock-down values up to its own (at
    // the factory; CB+0x3B1 its own, CB+0x3B2 a mask of those it allows, bit n-1 for n), then the
    // digit of the CB this dashboard brings. Lock-down n is digit n-1.
    out.fuses.assign(12 * 8, 0);
    const auto burn = [&](u32 value) {
        if (value >= 1 && value <= 16) out.fuses[16 + (value - 1) / 2] |= (value - 1) % 2 ? 0x0f : 0xf0;
    };
    for (u32 n = 1; n <= 16; ++n)
        if ((be16(&cb_launch[0x3b2]) >> (n - 1) & 1) && n <= cb_launch[0x3b1]) burn(n);
    burn(cb_a[0x3b1]);
    // Free60's Fusesets page: line 0 its sample value, line 1 a phat retail console's, the CPU
    // key twice over in lines 3-6, and one digit of lines 7-11 for each update taken.
    const u8 head[16] = {0xc0, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x0f, 0x0f, 0x0f, 0x0f, 0x0f, 0x0f, 0x0f, 0xf0};
    std::copy(std::begin(head), std::end(head), out.fuses.begin());
    for (u32 line = 3; line < 7; ++line) std::copy_n(CPU_KEY.begin() + (line < 5 ? 0 : 8), 8, out.fuses.begin() + 8 * line);
    for (u32 digit = 0; digit < UPDATE_SEQUENCE; ++digit) out.fuses[56 + digit / 2] |= digit % 2 ? 0x0f : 0xf0;

    bytes ce, smc;
    if (std::string error = jtag_parts(jtag, key_1bl, ce, smc); !error.empty()) return error;
    smc.resize(SMC_BYTES);
    const bytes smc_stored = smc_crypt(smc, false);

    // CB's pairing: 16 bytes of this console's own. Its byte 3 is the update sequence CD wants to
    // match the count in fuse lines 7-11, kept 0 here; the paired CF carries the sequence itself.
    key16 pairing;
    {
        const std::string text = "CB pairing " + std::to_string(seed);
        const std::array<u8, 32> hash = sha256({reinterpret_cast<const u8 *>(text.data()), text.size()});
        std::copy_n(hash.begin(), pairing.size(), pairing.begin());
        pairing[3] = 0;
    }

    // imgbuild's layout: the header, the SMC at 0x1000, the keyvault at 0x4000, the boot loaders
    // end to end from 0x8000, the update pair at the next 16 KiB boundary. A stage keeps its own
    // salt where it has one: the stage before checks a hash that covers it.
    flash_image flash;
    std::string error;
    u32 offset = 0x8000;
    key16 previous{};
    const key16 no_salt{};
    for (const bytes *source : std::initializer_list<const bytes *>{&cb_a, &cb_b_file, &cd_file, &ce}) {
        bytes plain = *source;
        const std::span<const u8> own_salt = std::span<const u8>(*source).subspan(0x10, 16);
        const bool salted = std::any_of(own_salt.begin(), own_salt.end(), [](u8 b) { return b != 0; });
        const std::span<const u8> salt = salted ? own_salt : std::span<const u8>(no_salt);
        key16 key;
        if (source == &cb_a) {
            // A split CB's pairing is CB_B's (it hands CB_B+0x20 on to CD+0x20); CB_A's stays zero.
            key = hkey(key_1bl, {salt});
            std::fill_n(plain.begin() + 0x20, 0x20, 0);
        } else if (source == &cb_b_file) {
            key = cb_b_key(previous, cb_a, salt, CPU_KEY);
            const std::array<u8, 32> paired = cb_pairing(key, pairing, smc_stored);
            std::copy(paired.begin(), paired.end(), plain.begin() + 0x20);
        } else {
            key = hkey(previous, {salt});
        }
        previous = key;
        const bytes stored = stage_crypt(plain, 0x10, key, salt);
        if (error = flash.put(offset, stored, "a boot loader"); !error.empty()) return error;
        offset += static_cast<u32>(stored.size());
    }
    const u32 slot = (offset + SMALL_BLOCK - 1) & ~(SMALL_BLOCK - 1);

    // The system update: its loaders (xboxupd.bin: CF, then CG at the next 16 bytes, as long as
    // CF+0x1C says) for the first update slot, and its flash files.
    std::map<std::string, bytes> packed;
    if (error = stfs_files(update, packed); !error.empty()) return error;
    const bytes &loaders = packed["xboxupd.bin"];
    if (loaders.size() < 0x340 || std::memcmp(loaders.data(), "CF", 2)) return "the package's system update has no update loaders";
    const u32 cf_size = be32(&loaders[12]), cf_span = align16(cf_size), cg_size = be32(&loaders[0x1c]);
    if (cf_size < 0x340 || cf_span >= UPDATE_SLOT || u64(cf_span) + cg_size > loaders.size() ||
        std::memcmp(&loaders[cf_span], "CG", 2))
        return "the package's system update has no CG after its CF";
    const std::span<const u8> cf(loaders.data(), cf_size), cg(loaders.data() + cf_span, cg_size);
    // What of CG does not fit in the slot after CF goes in whole blocks past both slots, listed
    // at CF+0x30.
    const u32 first = std::min(cg_size, UPDATE_SLOT - cf_span);
    std::vector<u16> cg_blocks;
    for (u32 from = first, at = slot + UPDATE_SLOTS; from < cg_size; from += SMALL_BLOCK, at += SMALL_BLOCK) {
        if (error = flash.put(at, cg.subspan(from, std::min(SMALL_BLOCK, cg_size - from)), "CG"); !error.empty()) return error;
        cg_blocks.push_back(static_cast<u16>(at / SMALL_BLOCK));
    }
    if (cg_blocks.size() * 2 + 2 > 0x1e0) return "the update's CG takes more blocks than its CF can list";
    const u32 word = (u32(pairing[0]) << 24) | (u32(pairing[1]) << 16) | (u32(pairing[2]) << 8) | UPDATE_SEQUENCE;
    if (error = flash.put(slot, pair_cf(cf, key_1bl, word, cg_blocks), "CF"); !error.empty()) return error;
    if (error = flash.put(slot + cf_span, cg.first(first), "CG"); !error.empty()) return error;
    if (error = flash.put(0x1000, smc_stored, "the SMC image"); !error.empty()) return error;
    if (error = flash.put(0x4000, kv_wrap(keyvault(seed), CPU_KEY), "the keyvault"); !error.empty()) return error;

    // The flash header (Free60 imgbuild's), in a page of zeros.
    bytes header(PAGE);
    put16(&header[0], 0xff4f);
    put16(&header[2], 1888);
    put32(&header[8], 0x8000);    // CB
    put32(&header[0xc], slot);    // the first update slot
    const std::string copyright = "zeropair image, emusyne x360_nand, CB=" + std::to_string(be16(&cb_a[2]));
    std::copy(copyright.begin(), copyright.end(), header.begin() + 0x10);
    put32(&header[0x60], KV_BYTES);
    put32(&header[0x64], slot); // the update slots
    put16(&header[0x68], 2);    // of them
    put16(&header[0x6a], 0x0712);
    put32(&header[0x6c], 0x4000); // the keyvault
    put32(&header[0x78], SMC_BYTES);
    put32(&header[0x7c], 0x1000); // the SMC image
    if (error = flash.put(0, header, "the header"); !error.empty()) return error;

    // The whole flash, as xeBuild lays one out: the boot image, the donor SMC config in the four
    // config blocks, and the file system after the boot image and its update slots.
    bytes &data = flash.data;
    u32 boot_end = FLASH_BYTES;
    const auto erased = [&](u32 from) { return std::all_of(data.begin() + from, data.begin() + from + SMALL_BLOCK, [](u8 b) { return b == 0xff; }); };
    while (boot_end >= SMALL_BLOCK && erased(boot_end - SMALL_BLOCK)) boot_end -= SMALL_BLOCK;
    const u32 config_block = FLASH_BYTES / SMALL_BLOCK - RESERVED_BLOCKS - CONFIG_BLOCKS, boot_blocks = boot_end / SMALL_BLOCK;
    if (boot_blocks > config_block) return "the boot image runs into the flash's config blocks";
    std::copy(smc_config.begin(), smc_config.end(), data.begin() + size_t(config_block) * SMALL_BLOCK);
    std::vector<u32> reserved;
    for (u32 b = 0; b < boot_blocks; ++b) reserved.push_back(b);
    for (u32 b = 0; b < CONFIG_BLOCKS; ++b) reserved.push_back(config_block + b);
    for (u32 b = slot / SMALL_BLOCK; b < (slot + UPDATE_SLOTS) / SMALL_BLOCK; ++b) reserved.push_back(b);
    // The update's flash files ($flash_NAME as NAME, crl.bin, dae.bin) that xeBuild's list for the
    // version keeps, and the files its patches apply to.
    const std::set<std::string_view> kept(std::begin(FLASH_FILES), std::end(FLASH_FILES));
    std::map<std::string, bytes> files;
    for (auto &[name, body] : packed) {
        const std::string leaf = name.starts_with("$flash_") ? name.substr(7) : name == "crl.bin" || name == "dae.bin" ? name : "";
        if (!leaf.empty() && kept.contains(lower(leaf))) files[leaf] = std::move(body);
    }
    std::vector<std::string> bases;
    for (const auto &[name, body] : files) {
        const size_t dot = name.rfind('.');
        if (dot == std::string::npos || (name.substr(dot) != ".xexp" && name.substr(dot) != ".xttp")) continue;
        if (const std::string base = name.substr(0, name.size() - 1); patch_bases.contains(base)) bases.push_back(base);
    }
    for (const std::string &base : bases) files.try_emplace(base, patch_bases[base]);
    const u32 first_free = std::max(boot_blocks, (slot + UPDATE_SLOTS) / SMALL_BLOCK);
    const u32 root = file_system(data, files, first_free, config_block, reserved, error);
    if (!error.empty()) return error;

    // Every page with spare bytes naming its block (the small-block layout: the block number in
    // bytes 0-1, FFh in byte 5 for a good block) and the ECC; the file system's root block also its
    // sequence (bytes 2, 3, 4 and 6; the highest is current) and type.
    out.nand.assign(size_t(FLASH_BYTES / PAGE) * RAW_PAGE, 0);
    for (u32 page = 0; page < FLASH_BYTES / PAGE; ++page) {
        u8 *raw = &out.nand[size_t(page) * RAW_PAGE], *spare = raw + PAGE;
        const u32 block = page / (SMALL_BLOCK / PAGE);
        std::copy_n(data.begin() + size_t(page) * PAGE, PAGE, raw);
        spare[0] = static_cast<u8>(block);
        spare[1] = static_cast<u8>(block >> 8);
        spare[5] = 0xff;
        if (block == root) {
            spare[2] = 1;
            spare[12] = FS_ROOT_TYPE;
        }
        page_ecc_set(raw);
    }
    return {};
}
} // namespace XBOX360::setup
