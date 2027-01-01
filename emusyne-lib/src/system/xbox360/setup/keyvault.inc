namespace {
// A well-formed CPU key (53 of its first 106 bits set, the last 22 their check bits: J-Runner's
// rule), made up: every console built here has it, as every one x360_nand.py builds does.
constexpr std::array<u8, 16> CPU_KEY{0x1d, 0x0f, 0x4d, 0x9a, 0x9c, 0x3e, 0x9a, 0x30,
                                     0x7a, 0xa7, 0x87, 0x54, 0x57, 0xe8, 0x2d, 0x64};

// The keys the 1888 hypervisor wants filled in a console out of manufacturing, as (offset, size);
// tools/x360_nand.py says how that was found.
struct kv_span {
    u32 offset, size;
};

constexpr kv_span KV_PROVISIONED_HEAD[] = {{0x90, 16}, {0xa0, 16}, {0xb0, 12}, {0xbc, 12}, {0xc8, 2},
                                           {0xd0, 16}, {0xe0, 16}, {0xf0, 16}, {0x100, 16}, {0x110, 24}};

constexpr kv_span KV_PROVISIONED_TAIL[] = {{0x298, 0x1d0}, {0x468, 0x390}, {0x7f8, 0x1d0},
                                           {0x9c8, 0x1a8}, {0xb70, 0x1388}, {0x1ef8, 0x2108}};

// What some of them hold (Free60's KeyVault page): the console's and the motherboard's serial
// numbers, the game region, the console's, XEIKA's and Cardea's RSA private keys (1024, 2048 and
// 1024 bits) and the console certificate.
constexpr u32 KV_CONSOLE_SERIAL = 0xb0, KV_MOBO_SERIAL = 0xbc, KV_REGION = 0xc8, KV_CONSOLE_KEY = 0x298,
              KV_XEIKA_KEY = 0x468, KV_CARDEA_KEY = 0x7f8, KV_CONSOLE_CERT = 0x9c8;
constexpr u16 KV_REGION_NORTH_AMERICA = 0x00ff;

// The keyvault wrapped for a CPU key (J-Runner's encryptkv_hmac): its first 16 bytes an HMAC of
// the plain rest and the bytes 07 12, which key the RC4 over the rest.
bytes kv_wrap(std::span<const u8> plain, std::span<const u8> cpu_key) {
    const u8 version[2] = {0x07, 0x12};
    const key16 digest = hkey(cpu_key, {plain.subspan(16), version});
    bytes out(plain.begin(), plain.end());
    std::copy(digest.begin(), digest.end(), out.begin());
    rc4(hkey(cpu_key, {digest}), std::span<u8>(out).subspan(16));
    return out;
}

// CB_B's key, as CB_A makes it: HMAC(CB_A's key, CB_B's salt, the CPU key), and where CB_A has
// flag 0x1000 its own first 16 bytes after those, its flags zeroed.
key16 cb_b_key(const key16 &cb_a_key, std::span<const u8> cb_a_head, std::span<const u8> salt,
               std::span<const u8> cpu_key) {
    if (!(be16(cb_a_head.data() + 6) & 0x1000)) return hkey(cb_a_key, {salt, cpu_key});
    std::array<u8, 16> head;
    std::copy_n(cb_a_head.begin(), 16, head.begin());
    head[6] = head[7] = 0;
    return hkey(cb_a_key, {salt, cpu_key, head});
}

// CB's pairing data, the 32 bytes at CB+0x20: 16 of the console's own, then the first 16 bytes of
// HMAC-SHA1(CPU key, CB's key, those 16, the rotate-sum of the flash's SMC image as stored).
std::array<u8, 32> cb_pairing(const key16 &cb_key, const key16 &nonce, std::span<const u8> smc_stored) {
    u64 s0 = 0, s1 = 0;
    for (size_t at = 0; at < smc_stored.size(); at += 4) {
        const u32 word = be32(smc_stored.data() + at);
        s0 = std::rotl(s0 + word, 29);
        s1 = std::rotl(s1 - word, 31);
    }
    std::array<u8, 16> rotsum;
    put32(rotsum.data(), static_cast<u32>(s0 >> 32));
    put32(rotsum.data() + 4, static_cast<u32>(s0));
    put32(rotsum.data() + 8, static_cast<u32>(s1 >> 32));
    put32(rotsum.data() + 12, static_cast<u32>(s1));
    const key16 check = hkey(CPU_KEY, {cb_key, nonce, rotsum});
    std::array<u8, 32> out;
    std::copy(nonce.begin(), nonce.end(), out.begin());
    std::copy(check.begin(), check.end(), out.begin() + 16);
    return out;
}

// An update's CF paired to this console, as CD checks it: the blocks the rest of CG went to listed
// at CF+0x30, the slot's index at CF+0x21B, CB's pairing word with the update sequence in its low
// byte at CF+0x21C, and at CF+0x220 the first 16 bytes of HMAC-SHA1(CPU key, CF[0:0x220]).
bytes pair_cf(std::span<const u8> stored, std::span<const u8> key_1bl, u32 word, const std::vector<u16> &cg_blocks) {
    const std::span<const u8> salt = stored.subspan(0x20, 16);
    const key16 key = hkey(key_1bl, {salt});
    bytes plain = stage_crypt(stored, 0x20, key, key);
    put16(&plain[0x30], static_cast<u32>(cg_blocks.size()));
    for (size_t i = 0; i < cg_blocks.size(); ++i) put16(&plain[0x32 + 2 * i], cg_blocks[i]);
    plain[0x21b] = 0;
    put32(&plain[0x21c], word);
    const key16 check = hkey(CPU_KEY, {std::span<const u8>(plain).first(0x220)});
    std::copy(check.begin(), check.end(), plain.begin() + 0x220);
    return stage_crypt(plain, 0x20, key, salt);
}
} // namespace
