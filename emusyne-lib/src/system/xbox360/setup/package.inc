namespace {
// A read-only STFS package's files (Free60's STFS page): the volume descriptor at 0x379, data from
// the header's size rounded up to 4 KiB, each 0xAA data blocks preceded by their level-0 hash table
// and a level-1 table before the second group, file table entries of 0x40 bytes. Folders left out.
std::string stfs_files(const bytes &data, std::map<std::string, bytes> &out) {
    constexpr u32 BLOCK = 0x1000, GROUP = 0xaa, LEVEL1 = 0x70e4;
    const char *const cut_short = "the package's system update is cut short";
    if (data.size() < 0x1000 || (std::memcmp(data.data(), "CON ", 4) && std::memcmp(data.data(), "LIVE", 4) &&
                                std::memcmp(data.data(), "PIRS", 4)))
        return "the package's system update is not an STFS package";
    const u64 base = (u64(be32(&data[0x340])) + BLOCK - 1) & ~u64(BLOCK - 1);
    const u8 *vd = &data[0x379];
    if (!(vd[2] & 1)) return "the package's system update has two hash tables a level, which is not read here";
    const u32 table_blocks = vd[3] | (vd[4] << 8), table_start = le24(vd + 5);
    const auto backing = [&](u32 block) {
        u32 n = block + (block + GROUP) / GROUP;
        if (block >= GROUP) n += (block + LEVEL1) / LEVEL1;
        return base + u64(n) * BLOCK;
    };
    // A block's entry in its group's level-0 table (0x18 bytes: a SHA-1, a state, the next block).
    const auto next_block = [&](u32 block, u32 &next) {
        u32 n = block / GROUP * (GROUP + 1);
        if (block >= GROUP) n += (block + LEVEL1) / LEVEL1;
        const u64 entry = base + u64(n) * BLOCK + 0x18 * (block % GROUP);
        if (entry + 0x18 > data.size()) return false;
        next = (u32(data[entry + 0x15]) << 16) | (u32(data[entry + 0x16]) << 8) | data[entry + 0x17];
        return true;
    };
    const auto read = [&](u32 start, u32 count, bool contiguous, bytes &into) {
        into.clear();
        for (u32 block = start, i = 0; i < count; ++i) {
            if (block >= LEVEL1 || backing(block) + BLOCK > data.size()) return false;
            into.insert(into.end(), data.begin() + backing(block), data.begin() + backing(block) + BLOCK);
            if (contiguous) ++block;
            else if (!next_block(block, block)) return false;
        }
        return true;
    };
    bytes table;
    if (!read(table_start, table_blocks, false, table)) return cut_short;
    struct entry {
        std::string name;
        bool folder, contiguous;
        u32 blocks, start, size;
        s32 parent;
    };
    std::vector<entry> entries;
    for (size_t at = 0; at + 0x40 <= table.size() && table[at]; at += 0x40) {
        const u8 *e = &table[at], flags = e[0x28];
        entries.push_back({std::string(reinterpret_cast<const char *>(e), flags & 0x3f), (flags & 0x80) != 0,
                           (flags & 0x40) != 0, le24(e + 0x29), le24(e + 0x2f), be32(e + 0x34),
                           static_cast<s16>(be16(e + 0x32))});
    }
    for (const entry &e : entries) {
        if (e.folder) continue;
        std::string path = e.name;
        for (s32 parent = e.parent, depth = 0; parent >= 0 && parent < s32(entries.size()) && depth < 32; ++depth) {
            path = entries[parent].name + "/" + path;
            parent = entries[parent].parent;
        }
        bytes body;
        if (!read(e.start, e.blocks, e.contiguous, body) || body.size() < e.size) return cut_short;
        body.resize(e.size);
        out[path] = std::move(body);
    }
    return {};
}

std::string lower(std::string text) {
    for (char &c : text)
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + 32);
    return text;
}

// The package's files a console is built from, each by its SHA-256 in release V3.4.0 r8.
struct package_file {
    const char *path, *sha256;
};
constexpr package_file CB_LAUNCH{"xeBuild/common/cb_1888.bin", "743ceb0429006cdb1373f5c55ac7a2e4cac24674ef6c0f0ebe55cacb4d406204"};
constexpr package_file CB_A{"xeBuild/common/cba_1942.bin", "c14f8556bf1b5fe82bc784bb42f893cd6012dd87fc4487aafb971877d69c02c0"};
constexpr package_file CB_B{"xeBuild/common/cbb_1942.bin", "8a3bcb37e4f0129a93f0af8a3dd707b810df5bddd57c34ac24aa7e6a8805b43c"};
constexpr package_file CD{"xeBuild/common/cd_1942.bin", "63810074cac8271d9bd1b630028000341c77482d8578ee222f806626d51d4c62"};
constexpr package_file JTAG{"common/xell-images/jtag/xenon.bin", "f10761238bbdbf835d0bba7c08b3713c1e7daef2a8f967efde86a8f7a8bec89a"};
constexpr package_file SMC_CONFIG{"xeBuild/Donor Files/smc_config/Xenon.bin", "13eed73742e4c082aa263b227927ffea3feed73664be063b756c323f577e33e5"};
constexpr package_file UPDATE{"xeBuild/17559/su20076000_00000000", "8119312192ad3ac41345336c6302a97bc471af2ab6689f04ffe92e9e07bc7c45"};

// The files an update's patches (.xexp, .xttp) apply to, which it does not carry: xeBuild keeps copies.
constexpr package_file PATCH_BASES[] = {
    {"xeBuild/common/ximedic.xex", "d677bd35349c9567e12fd9099fb8803301e2a6f9d9cb21c619feea89e6a7e24e"},
    {"xeBuild/common/xenonclatin.xtt", "977bbe13d5545d300e57dacf9dff492476452f50880ef3868d3aa308d041187d"},
    {"xeBuild/common/xenonjklatin.xtt", "9f20409bbe22ca92d483c24aa0930ac8ec761712c16d00c477f145071e707425"}};

// The boot ROM's key, as xeBuild/options.ini gives it (a settings file, so the key is what is known).
constexpr char KEY_1BL_SHA256[] = "d59238767d1bde5b98c35c6bb48a4f5a48fc7e0d2d187a0715b897aa86af8bc1";

// The boot ROM's RSA public key (XECRYPT_RSAPUB_2048), the same in every retail console: CD reads it
// from the ROM to check the update loader's signature. The package does not hold it.
// tools/x360_inputs.py finds the same bytes from the signatures of the package's CFs.
constexpr u8 ROM_PUBLIC_KEY[0x110] = {
    0x00, 0x00, 0x00, 0x20, 0x00, 0x01, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0xe9, 0x8d, 0xb5, 0xdc, 0xaf, 0x38, 0x8e, 0xf1, 0x38, 0x9e, 0x28, 0xcb, 0x4a, 0x11, 0xc8, 0x22,
    0x52, 0xe1, 0x1f, 0x53, 0x45, 0x56, 0x60, 0xa2, 0x52, 0xd4, 0xd1, 0x68, 0x4e, 0xcc, 0x80, 0x99,
    0xd7, 0x5c, 0x40, 0xc5, 0xaf, 0x73, 0x0c, 0xcf, 0x44, 0x06, 0xb0, 0x6d, 0x16, 0x91, 0x08, 0x38,
    0xb3, 0x00, 0x2d, 0xbc, 0xeb, 0x1d, 0x0c, 0x1d, 0xc5, 0xc6, 0x68, 0x0b, 0x80, 0x4c, 0x62, 0x0b,
    0x7e, 0xe8, 0x72, 0x0c, 0xcf, 0x1d, 0xb4, 0xbd, 0xee, 0x4b, 0x11, 0x36, 0xd1, 0xc9, 0x92, 0x1f,
    0xe9, 0xae, 0xc0, 0x51, 0x52, 0x51, 0xf7, 0x23, 0xd6, 0xbc, 0xf4, 0xe9, 0x58, 0x87, 0x40, 0xb1,
    0x02, 0x66, 0x5a, 0x43, 0xeb, 0x67, 0x5f, 0x50, 0x94, 0x32, 0x34, 0x7a, 0xa7, 0x50, 0xd9, 0xb4,
    0x14, 0x4e, 0xb0, 0x02, 0x31, 0x8b, 0xa7, 0x00, 0x9a, 0x12, 0xc8, 0x3b, 0x8f, 0x76, 0xe4, 0x8f,
    0x33, 0xb5, 0xcd, 0x0c, 0x24, 0x6d, 0x2a, 0xe5, 0x57, 0xa0, 0x44, 0x76, 0x78, 0x41, 0xf4, 0x8f,
    0xcb, 0x3a, 0xb5, 0x0e, 0xa1, 0xa2, 0x56, 0x6d, 0x17, 0xdb, 0x32, 0xcc, 0xb8, 0x5a, 0x5f, 0xae,
    0xed, 0x9a, 0x62, 0x31, 0x5d, 0x88, 0x7f, 0x6d, 0x9a, 0x53, 0x80, 0xb0, 0x34, 0xc7, 0x42, 0x51,
    0x2d, 0x94, 0x4d, 0x86, 0x09, 0x32, 0x8f, 0x71, 0xa7, 0xba, 0x16, 0x6c, 0xe6, 0xdc, 0x6b, 0x64,
    0x61, 0x7d, 0x16, 0xb5, 0x20, 0x51, 0xd0, 0xb1, 0x1f, 0xfe, 0x1e, 0x35, 0x56, 0x9a, 0x76, 0x4d,
    0x62, 0x7f, 0x5d, 0xf4, 0xb8, 0x7d, 0xc4, 0x18, 0x2c, 0x81, 0xb7, 0xaf, 0xe4, 0x7d, 0x13, 0x5d,
    0xf4, 0x0f, 0x63, 0x05, 0x3f, 0x1a, 0xed, 0xed, 0x4b, 0xee, 0xfd, 0x6d, 0x74, 0xe6, 0xa5, 0x92,
    0xa7, 0x99, 0x81, 0x73, 0x95, 0xd8, 0xc7, 0xa5, 0xa1, 0xc7, 0x7b, 0x09, 0x05, 0x85, 0x41, 0x04,
};

bool hex_bytes(std::string_view text, u8 *out, size_t count) {
    const auto digit = [](char c) {
        const char letter = static_cast<char>(c | 0x20);
        return c >= '0' && c <= '9' ? c - '0' : letter >= 'a' && letter <= 'f' ? letter - 'a' + 10 : -1;
    };
    if (text.size() != count * 2) return false;
    for (size_t i = 0; i < count; ++i) {
        const int high = digit(text[2 * i]), low = digit(text[2 * i + 1]);
        if (high < 0 || low < 0) return false;
        out[i] = static_cast<u8>(high << 4 | low);
    }
    return true;
}

// The boot ROM's key: xeBuild/options.ini's "1blkey = " and 32 hex digits, a line of its own.
bool options_key(const bytes &ini, bytes &key) {
    const std::string text(ini.begin(), ini.end());
    const std::string_view blank = " \t\r\v\f";
    for (size_t at = 0; at < text.size();) {
        const size_t end = std::min(text.find('\n', at), text.size());
        std::string_view line(text.data() + at, end - at);
        at = end + 1;
        line.remove_prefix(std::min(line.find_first_not_of(blank), line.size()));
        if (!line.starts_with("1blkey")) continue;
        line.remove_prefix(6);
        line.remove_prefix(std::min(line.find_first_not_of(blank), line.size()));
        if (!line.starts_with('=')) continue;
        line.remove_prefix(1);
        line.remove_prefix(std::min(line.find_first_not_of(blank), line.size()));
        line = line.substr(0, line.find_last_not_of(blank) + 1);
        key.resize(16);
        if (hex_bytes(line, key.data(), 16)) return true;
    }
    return false;
}
} // namespace
