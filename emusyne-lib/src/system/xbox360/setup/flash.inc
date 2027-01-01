namespace {
constexpr u32 PAGE = 0x200, SPARE = 0x10, RAW_PAGE = PAGE + SPARE, SMALL_BLOCK = 0x4000;
constexpr u32 FLASH_BYTES = 16u << 20, KV_BYTES = 0x4000, SMC_BYTES = 0x3000;

// Two 64 KiB update slots; four config blocks just below the 32 reserved blocks at the top.
constexpr u32 UPDATE_SLOT = 0x10000, UPDATE_SLOTS = 2 * UPDATE_SLOT, CONFIG_BLOCKS = 4, RESERVED_BLOCKS = 0x20;

// The flash file system's block map: a free block, one the file system leaves alone, a chain's last.
constexpr u16 FS_FREE = 0x1ffe, FS_RESERVED = 0x1ffb, FS_LAST = 0x1fff;
constexpr u8 FS_ROOT_TYPE = 0x30;

// The update this console has taken: its sequence, one fuse of lines 7-11.
constexpr u32 UPDATE_SEQUENCE = 1;

// The flash's logical bytes, and what has been put where: nothing may overlap.
struct flash_image {
    std::string put(u32 offset, std::span<const u8> blob, const char *what) {
        if (u64(offset) + blob.size() > data.size()) return std::string(what) + " does not fit in the flash";
        for (const auto &[start, end] : placed)
            if (offset < end && start < offset + blob.size()) return std::string(what) + " overlaps another part of the flash";
        std::copy(blob.begin(), blob.end(), data.begin() + offset);
        placed.emplace_back(offset, static_cast<u32>(offset + blob.size()));
        return {};
    }
    bytes data = bytes(FLASH_BYTES, 0xff);
    std::vector<std::pair<u32, u32>> placed;
};

// A package's flash image as logical bytes: its spare bytes dropped where the file carries them
// (libxenon's test: block 0 and block 1 name themselves in their spare bytes, or the first page's
// ECC holds).
bool logical_image(const bytes &raw, bytes &out) {
    const auto named = [&](u32 page_at, u32 low, u32 valid, u32 block) {
        const u8 *spare = raw.data() + page_at + PAGE;
        return (spare[low] | (spare[low + 1] << 8)) == block && spare[valid] == 0xff;
    };
    bool spares = false;
    if (raw.size() >= RAW_PAGE && raw.size() % RAW_PAGE == 0) {
        if (raw.size() >= 0x4410) {
            const u8 *first = raw.data() + PAGE, *second = raw.data() + 0x4400;
            spares = (named(0, 0, 5, 0) && named(0x4200, 0, 5, 1)) || (named(0, 1, 5, 0) && named(0x4200, 1, 5, 1)) ||
                     ((second[1] | (second[2] << 8)) == 0 && second[0] == 0xff && first[0] == 0xff);
        }
        spares = spares || page_ecc_ok(raw.data());
    }
    if (!spares) {
        out = raw;
        return raw.size() % PAGE == 0;
    }
    out.clear();
    for (size_t at = 0; at < raw.size(); at += RAW_PAGE) out.insert(out.end(), raw.begin() + at, raw.begin() + at + PAGE);
    return true;
}

// The base kernel (CE, plain, its key where its salt was: CD's hash of it covers that and its
// padding) and the SMC image (plain) of a stock image whose boot loaders are zero-paired.
std::string jtag_parts(const bytes &raw, std::span<const u8> key_1bl, bytes &ce, bytes &smc) {
    bytes image;
    if (!logical_image(raw, image) || image.size() < 0x8000 || be16(image.data()) != 0xff4f)
        return "the package's Xenon JTAG image is not a flash image";
    const u32 smc_offset = be32(&image[0x7c]), smc_length = be32(&image[0x78]);
    if (u64(smc_offset) + smc_length > image.size()) return "the package's Xenon JTAG image has no SMC image";
    smc = smc_crypt(std::span<const u8>(image).subspan(smc_offset, smc_length), true);
    // The stages lie end to end from the header's offset, each padded to 16 bytes: CB (or CB_A and
    // CB_B), CD, CE. A stage's name is "C" and a letter whose low four bits tell them apart.
    struct stage {
        u32 ident;
        std::span<const u8> blob;
    };
    std::vector<stage> stages;
    for (u32 at = be32(&image[8]); stages.size() < 30 && u64(at) + 0x20 <= image.size();) {
        const u32 ident = image[at + 1] & 0xf, size = be32(&image[at + 12]), padded = align16(size);
        if ((image[at] != 'C' && image[at] != 'S') || (ident != 2 && ident != 4 && ident != 5)) break;
        if (size < 0x20 || u64(at) + padded > image.size()) break;
        stages.push_back({ident, std::span<const u8>(image).subspan(at, padded)});
        at += padded;
        if (ident == 5) break;
    }
    const auto cbs = std::count_if(stages.begin(), stages.end(), [](const stage &s) { return s.ident == 2; });
    key16 previous{};
    bool keyed = false;
    u32 cbs_seen = 0;
    std::span<const u8> cb_a_head;
    const key16 no_cpu_key{};
    for (const stage &s : stages) {
        const bool first_cb = s.ident == 2 && !cbs_seen++;
        // Code stored plain is far from random (a glitch image's patched stages); CE is compressed.
        if (s.ident != 5 && entropy(s.blob.subspan(0x20)) < 7.5) continue;
        const std::span<const u8> salt = s.blob.subspan(0x10, 16);
        key16 key;
        if (first_cb) {
            key = hkey(key_1bl, {salt});
            cb_a_head = s.blob.first(16);
        } else if (!keyed) {
            break;
        } else if (s.ident == 2 && cbs == 2) {
            key = cb_b_key(previous, cb_a_head, salt, no_cpu_key);
        } else {
            key = hkey(previous, {salt});
        }
        previous = key;
        keyed = true;
        if (s.ident == 5) {
            ce = stage_crypt(s.blob, 0x10, key, key);
            return {};
        }
    }
    return "the package's Xenon JTAG image does not hold the stock boot loaders and base kernel";
}

// The update's flash files a 17559 console keeps, lower case: xeBuild's list for the version (the
// [flashfs] and [security] sections of its 17559/xl_both/_jtag.ini).
constexpr std::string_view FLASH_FILES[] = {
    "aac.xexp", "bootanim.xex", "createprofile.xex", "crl.bin", "dae.bin", "dash.xex", "deviceselector.xex",
    "extended.bin", "gamerprofile.xex", "hud.xex", "huduiskin.xex", "mfgbootlauncher.xex", "minimediaplayer.xex",
    "nomni.xexp", "nomnifwk.xexp", "nomnifwm.xexp", "secdata.bin", "segoexbox-light.xtt", "signin.xex",
    "updater.xex", "vk.xex", "xam.xex", "xenonclatin.xtt", "xenonclatin.xttp", "xenonjklatin.xtt",
    "xenonjklatin.xttp", "ximecore.xex", "ximedic.xex", "ximedic.xexp"};

// The flash file system (Free60's NAND_File_System): files in whole 16 KiB blocks from
// `first_block`, chained through a block map and listed in a root block after them. The root
// block's even pages hold 256 big-endian map entries each, its odd pages 16 entries of 0x20 bytes
// (the name in 0x16, the first block, the size, a time stamp). Returns the root's block, or 0.
u32 file_system(bytes &flash, const std::map<std::string, bytes> &files, u32 first_block, u32 last_block,
                const std::vector<u32> &reserved, std::string &error) {
    std::vector<u16> block_map(SMALL_BLOCK / PAGE / 2 * 256, FS_FREE);
    for (const u32 b : reserved) block_map[b] = FS_RESERVED;
    bytes listing;
    u32 next = first_block;
    for (const auto &[name, body] : files) {
        const u32 count = static_cast<u32>((body.size() + SMALL_BLOCK - 1) / SMALL_BLOCK);
        if (name.size() > 0x16) error = name + ": a flash file's name is longer than 22 bytes";
        else if (next + count + 1 > last_block) error = name + ": the flash file system is full";
        if (!error.empty()) return 0;
        for (u32 i = 0; i < count; ++i) {
            const size_t from = size_t(i) * SMALL_BLOCK, bytes_here = std::min<size_t>(SMALL_BLOCK, body.size() - from);
            std::copy_n(body.begin() + from, bytes_here, flash.begin() + size_t(next + i) * SMALL_BLOCK);
            block_map[next + i] = static_cast<u16>(i + 1 < count ? next + i + 1 : FS_LAST);
        }
        u8 entry[0x20]{};
        std::copy(name.begin(), name.end(), entry);
        put16(entry + 0x16, count ? next : FS_LAST);
        put32(entry + 0x18, static_cast<u32>(body.size()));
        listing.insert(listing.end(), entry, entry + sizeof entry);
        next += count;
    }
    if (listing.size() / 0x20 > SMALL_BLOCK / PAGE / 2 * 16) {
        error = "more flash files than the root block lists";
        return 0;
    }
    const u32 root = next;
    block_map[root] = FS_LAST;
    listing.resize(SMALL_BLOCK / 2);
    u8 *block = &flash[size_t(root) * SMALL_BLOCK];
    for (u32 pair = 0; pair < SMALL_BLOCK / PAGE / 2; ++pair) {
        for (u32 i = 0; i < 256; ++i) put16(block + pair * 2 * PAGE + 2 * i, block_map[pair * 256 + i]);
        std::copy_n(listing.begin() + pair * PAGE, PAGE, block + (pair * 2 + 1) * PAGE);
    }
    return root;
}
} // namespace
