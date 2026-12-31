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
namespace {

constexpr u32 PAGE = 0x200, SPARE = 0x10, RAW_PAGE = PAGE + SPARE, SMALL_BLOCK = 0x4000;
constexpr u32 FLASH_BYTES = 16u << 20, KV_BYTES = 0x4000, SMC_BYTES = 0x3000;
// Two 64 KiB update slots; four config blocks just below the 32 reserved blocks at the top.
constexpr u32 UPDATE_SLOT = 0x10000, UPDATE_SLOTS = 2 * UPDATE_SLOT, CONFIG_BLOCKS = 4, RESERVED_BLOCKS = 0x20;
// The flash file system's block map: a free block, one the file system leaves alone, a chain's last.
constexpr u16 FS_FREE = 0x1ffe, FS_RESERVED = 0x1ffb, FS_LAST = 0x1fff;
constexpr u8 FS_ROOT_TYPE = 0x30;
constexpr u32 RSA_EXPONENT = 0x10001;
// The update this console has taken: its sequence, one fuse of lines 7-11.
constexpr u32 UPDATE_SEQUENCE = 1;

// A well-formed CPU key (53 of its first 106 bits set, the last 22 their check bits: J-Runner's
// rule), made up: every console built here has it, as every one x360_nand.py builds does.
constexpr std::array<u8, 16> CPU_KEY{0x1d, 0x0f, 0x4d, 0x9a, 0x9c, 0x3e, 0x9a, 0x30,
                                     0x7a, 0xa7, 0x87, 0x54, 0x57, 0xe8, 0x2d, 0x64};

using key16 = std::array<u8, 16>;

u16 be16(const u8 *p) { return static_cast<u16>((p[0] << 8) | p[1]); }
u32 be32(const u8 *p) { return (u32(p[0]) << 24) | (u32(p[1]) << 16) | (u32(p[2]) << 8) | p[3]; }
u32 le24(const u8 *p) { return u32(p[0]) | (u32(p[1]) << 8) | (u32(p[2]) << 16); }
void put16(u8 *p, u32 v) {
    p[0] = static_cast<u8>(v >> 8);
    p[1] = static_cast<u8>(v);
}
void put32(u8 *p, u32 v) {
    put16(p, v >> 16);
    put16(p + 2, v);
}
u32 align16(u32 v) { return (v + 0xf) & ~0xfu; }

std::array<u8, 32> sha256(std::span<const u8> data) {
    SHA256_CTX context;
    std::array<u8, 32> hash;
    SHA256_Init(&context);
    SHA256_Update(&context, data.data(), data.size());
    SHA256_Final(hash.data(), &context);
    return hash;
}

// The first 16 bytes of HMAC-SHA1 over the parts in order: every stage key is one.
key16 hkey(std::span<const u8> secret, std::initializer_list<std::span<const u8>> parts) {
    const sha1::hmac_key key(secret);
    sha1::context started = key.start();
    for (const std::span<const u8> part : parts) started.update(part);
    const sha1::digest digest = key.finish(started);
    key16 out;
    std::copy_n(digest.begin(), out.size(), out.begin());
    return out;
}

// A boot stage with RC4 run over everything after its salt, and `first` put where the salt sits:
// the salt to store a stage, its key to have it plain (as the stage before leaves it).
bytes stage_crypt(std::span<const u8> blob, u32 salt_at, const key16 &key, std::span<const u8> first) {
    bytes out(blob.begin(), blob.end());
    std::copy_n(first.begin(), 16, out.begin() + salt_at);
    rc4(key, std::span<u8>(out).subspan(salt_at + 16));
    return out;
}

// Bits a byte: code is far from 8.
double entropy(std::span<const u8> data) {
    if (data.empty()) return 0.0;
    std::array<u32, 256> counts{};
    for (const u8 b : data) ++counts[b];
    double sum = 0.0;
    for (const u32 c : counts)
        if (c) sum += double(c) / double(data.size()) * std::log2(double(c) / double(data.size()));
    return std::abs(sum);
}

// imgbuild's SMC scrambling: each byte XORed with a rolling key that the stored byte feeds.
bytes smc_crypt(std::span<const u8> data, bool decrypt) {
    std::array<u8, 4> key{0x42, 0x75, 0x4e, 0x79};
    bytes out(data.size());
    for (size_t i = 0; i < data.size(); ++i) {
        const u8 result = data[i] ^ key[i & 3];
        const u32 mod = u32(decrypt ? data[i] : result) * 0xfb;
        out[i] = result;
        key[(i + 1) & 3] = static_cast<u8>(key[(i + 1) & 3] + mod);
        key[(i + 2) & 3] = static_cast<u8>(key[(i + 2) & 3] + (mod >> 8));
    }
    return out;
}

// ---------------------------------------------------------------- whole numbers
// 32-bit limbs, least significant first, no zero limb on top: the arithmetic RSA keys of up to 2048
// bits need, and no more.

using big = std::vector<u32>;

void trim(big &a) {
    while (!a.empty() && !a.back()) a.pop_back();
}

u32 bit_length(const big &a) { return a.empty() ? 0 : static_cast<u32>(a.size() * 32 - std::countl_zero(a.back())); }

int compare(const big &a, const big &b) {
    if (a.size() != b.size()) return a.size() < b.size() ? -1 : 1;
    for (size_t i = a.size(); i--;)
        if (a[i] != b[i]) return a[i] < b[i] ? -1 : 1;
    return 0;
}

big plus_small(big a, u32 v) {
    u64 carry = v;
    for (size_t i = 0; i < a.size() && carry; ++i) {
        carry += a[i];
        a[i] = static_cast<u32>(carry);
        carry >>= 32;
    }
    if (carry) a.push_back(static_cast<u32>(carry));
    return a;
}

// a - v, for a no less than v.
big minus_small(big a, u32 v) {
    for (size_t i = 0; i < a.size() && v; ++i) {
        const u32 before = a[i];
        a[i] -= v;
        v = before < v;
    }
    trim(a);
    return a;
}

u32 remainder_small(const big &a, u32 m) {
    u64 r = 0;
    for (size_t i = a.size(); i--;) r = ((r << 32) | a[i]) % m;
    return static_cast<u32>(r);
}

big quotient_small(const big &a, u32 m) {
    big q(a.size());
    u64 r = 0;
    for (size_t i = a.size(); i--;) {
        const u64 at = (r << 32) | a[i];
        q[i] = static_cast<u32>(at / m);
        r = at % m;
    }
    trim(q);
    return q;
}

big product(const big &a, const big &b) {
    big out(a.size() + b.size());
    for (size_t i = 0; i < a.size(); ++i) {
        u64 carry = 0;
        for (size_t j = 0; j < b.size(); ++j) {
            const u64 t = u64(a[i]) * b[j] + out[i + j] + carry;
            out[i + j] = static_cast<u32>(t);
            carry = t >> 32;
        }
        out[i + b.size()] = static_cast<u32>(carry);
    }
    trim(out);
    return out;
}

// Products modulo an odd number, Montgomery's way: numbers held as k limbs, each standing for
// itself times R (R = 2^32k).
struct montgomery {
    explicit montgomery(const big &modulus) : n(modulus), k(modulus.size()) {
        u32 inverse = n[0]; // right to three bits for any odd number; each step doubles them
        for (u32 step = 0; step < 5; ++step) inverse *= 2 - n[0] * inverse;
        n0 = 0u - inverse;
        // R squared, by doubling 1.
        rr.assign(k, 0);
        rr[0] = 1;
        for (size_t i = 0; i < 64 * k; ++i) {
            u32 carry = 0;
            for (u32 &limb : rr) {
                const u32 next = limb >> 31;
                limb = (limb << 1) | carry;
                carry = next;
            }
            if (carry || !below_n(rr)) take_n(rr);
        }
    }

    // a * b / R, for a and b of k limbs below the modulus.
    [[nodiscard]] big times(const big &a, const big &b) const {
        big t(k + 2);
        for (size_t i = 0; i < k; ++i) {
            u64 carry = 0;
            for (size_t j = 0; j < k; ++j) {
                const u64 s = t[j] + u64(a[j]) * b[i] + carry;
                t[j] = static_cast<u32>(s);
                carry = s >> 32;
            }
            u64 s = t[k] + carry;
            t[k] = static_cast<u32>(s);
            t[k + 1] = static_cast<u32>(s >> 32);
            const u32 m = t[0] * n0;
            carry = (t[0] + u64(m) * n[0]) >> 32;
            for (size_t j = 1; j < k; ++j) {
                s = t[j] + u64(m) * n[j] + carry;
                t[j - 1] = static_cast<u32>(s);
                carry = s >> 32;
            }
            s = t[k] + carry;
            t[k - 1] = static_cast<u32>(s);
            t[k] = t[k + 1] + static_cast<u32>(s >> 32);
        }
        const bool over = t[k] != 0;
        t.resize(k);
        if (over || !below_n(t)) take_n(t);
        return t;
    }

    // base ^ exponent modulo the modulus, for a base below it.
    [[nodiscard]] big power(big base, const big &exponent) const {
        base.resize(k);
        const big x = times(base, rr);
        big one(k);
        one[0] = 1;
        big acc = times(one, rr);
        for (u32 bit = bit_length(exponent); bit--;) {
            acc = times(acc, acc);
            if (exponent[bit / 32] >> (bit % 32) & 1) acc = times(acc, x);
        }
        acc = times(acc, one);
        trim(acc);
        return acc;
    }

    big n;
    size_t k;
    u32 n0{}; // -1/n modulo 2^32
    big rr;   // R squared modulo n

private:
    [[nodiscard]] bool below_n(const big &a) const {
        for (size_t i = k; i--;)
            if (a[i] != n[i]) return a[i] < n[i];
        return false;
    }
    void take_n(big &a) const {
        u64 borrow = 0;
        for (size_t i = 0; i < k; ++i) {
            const u64 d = u64(a[i]) - n[i] - borrow;
            a[i] = static_cast<u32>(d);
            borrow = (d >> 32) & 1;
        }
    }
};

u32 power_small(u32 base, u32 exponent, u32 m) {
    u64 acc = 1, x = base % m;
    for (; exponent; exponent >>= 1, x = x * x % m)
        if (exponent & 1) acc = acc * x % m;
    return static_cast<u32>(acc);
}

// The RSA exponent's inverse modulo m (m not a multiple of it; the exponent is prime):
// (1 + k * m) / e, with k the one value below e that makes it whole.
big exponent_inverse(const big &m) {
    const u32 e = RSA_EXPONENT;
    const u32 k = (e - power_small(remainder_small(m, e), e - 2, e)) % e;
    return quotient_small(plus_small(product(m, big{k}), 1), e);
}

// ---------------------------------------------------------------- Python's random numbers
// random.Random(seed) for a whole seed, as CPython has it: MT19937 seeded by init_by_array over the
// seed's 32-bit words; getrandbits takes whole words, least significant first, the last one's top
// bits; a number below n is getrandbits(n's bit length), drawn again until it is below. The tool
// that first made these consoles drew their keyvaults from it, so a seed names the same console here.
struct python_random {
    explicit python_random(u64 seed) {
        const u32 key[2] = {static_cast<u32>(seed), static_cast<u32>(seed >> 32)};
        const u32 used = key[1] ? 2 : 1;
        mt[0] = 19650218u;
        for (u32 i = 1; i < 624; ++i) mt[i] = 1812433253u * (mt[i - 1] ^ (mt[i - 1] >> 30)) + i;
        u32 i = 1, j = 0;
        for (u32 k = 624; k; --k) {
            mt[i] = (mt[i] ^ ((mt[i - 1] ^ (mt[i - 1] >> 30)) * 1664525u)) + key[j] + j;
            if (++i >= 624) {
                mt[0] = mt[623];
                i = 1;
            }
            if (++j >= used) j = 0;
        }
        for (u32 k = 623; k; --k) {
            mt[i] = (mt[i] ^ ((mt[i - 1] ^ (mt[i - 1] >> 30)) * 1566083941u)) - i;
            if (++i >= 624) {
                mt[0] = mt[623];
                i = 1;
            }
        }
        mt[0] = 0x80000000u;
    }

    u32 word() {
        if (at >= 624) {
            const auto twist = [&](u32 i, u32 next, u32 far) {
                const u32 y = (mt[i] & 0x80000000u) | (mt[next] & 0x7fffffffu);
                mt[i] = mt[far] ^ (y >> 1) ^ ((y & 1) ? 0x9908b0dfu : 0);
            };
            for (u32 i = 0; i < 227; ++i) twist(i, i + 1, i + 397);
            for (u32 i = 227; i < 623; ++i) twist(i, i + 1, i - 227);
            twist(623, 0, 396);
            at = 0;
        }
        u32 y = mt[at++];
        y ^= y >> 11;
        y ^= (y << 7) & 0x9d2c5680u;
        y ^= (y << 15) & 0xefc60000u;
        return y ^ (y >> 18);
    }

    // getrandbits(count), count from 1: its words, least significant first, none trimmed.
    big bits(u32 count) {
        big out((count - 1) / 32 + 1);
        for (u32 &limb : out) {
            limb = word();
            if (count < 32) limb >>= 32 - count;
            count -= std::min(count, 32u);
        }
        return out;
    }

    // A number from 0 up to but not n.
    big below(const big &n) {
        for (;;) {
            big r = bits(bit_length(n));
            trim(r);
            if (compare(r, n) < 0) return r;
        }
    }
    u32 below(u32 n) {
        const big r = below(big{n});
        return r.empty() ? 0 : r[0];
    }

    // randbytes(count): getrandbits(8 * count), least significant byte first.
    void fill(u8 *out, u32 count) {
        const big value = bits(count * 8);
        for (u32 i = 0; i < count; ++i) out[i] = static_cast<u8>(value[i / 4] >> (8 * (i % 4)));
    }

    std::array<u32, 624> mt{};
    u32 at{624};
};

// ---------------------------------------------------------------- the keyvault

// A probable prime of `bits` bits whose predecessor the RSA exponent does not divide: random odd
// numbers with the top bit set, sieved by the first few primes, then 24 Fermat tests on random bases.
big probable_prime(python_random &rng, u32 bits) {
    for (;;) {
        big n = rng.bits(bits);
        n.back() |= 0x80000000u;
        n[0] |= 1;
        bool prime = true;
        for (const u32 p : {3u, 5u, 7u, 11u, 13u, 17u, 19u, 23u, 29u, 31u, 37u}) prime = prime && remainder_small(n, p);
        if (!prime) continue;
        const montgomery modulo(n);
        const big predecessor = minus_small(n, 1), bases = minus_small(n, 3);
        for (u32 round = 0; round < 24 && prime; ++round)
            prime = modulo.power(plus_small(rng.below(bases), 2), predecessor) == big{1};
        if (prime && remainder_small(predecessor, RSA_EXPONENT)) return n;
    }
}

// XeCrypt's big numbers: qwords, least significant first, each big-endian.
void put_bn(u8 *out, const big &value, u32 qwords) {
    for (u32 i = 0; i < qwords * 2; ++i) put32(out + 8 * (i / 2) + (i % 2 ? 0 : 4), i < value.size() ? value[i] : 0);
}

// XECRYPT_RSAPRV into `record`: the qword count, the public exponent, 8 reserved bytes, then the
// modulus, P, Q, the two CRT exponents and Q's inverse modulo P. Returns the modulus.
big rsa_private(python_random &rng, u32 bits, u8 *record) {
    big p, q;
    for (;;) {
        p = probable_prime(rng, bits / 2);
        q = probable_prime(rng, bits / 2);
        if (p != q && bit_length(product(p, q)) == bits) break;
    }
    if (compare(p, q) < 0) std::swap(p, q);
    const big n = product(p, q);
    const u32 qwords = bits / 64, half = qwords / 2;
    put32(record, qwords);
    put32(record + 4, RSA_EXPONENT);
    std::memset(record + 8, 0, 8);
    u8 *at = record + 16;
    put_bn(at, n, qwords);
    at += 8 * qwords;
    for (const big &part : {p, q, exponent_inverse(minus_small(p, 1)), exponent_inverse(minus_small(q, 1)),
                            montgomery(p).power(q, minus_small(p, 2))}) {
        put_bn(at, part, half);
        at += 8 * half;
    }
    return n;
}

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

// ---------------------------------------------------------------- the flash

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

// The update's flash files a 17559 console keeps, lower case: xeBuild's list for the version (the
// [flashfs] and [security] sections of its 17559/xl_both/_jtag.ini).
constexpr std::string_view FLASH_FILES[] = {
    "aac.xexp", "bootanim.xex", "createprofile.xex", "crl.bin", "dae.bin", "dash.xex", "deviceselector.xex",
    "extended.bin", "gamerprofile.xex", "hud.xex", "huduiskin.xex", "mfgbootlauncher.xex", "minimediaplayer.xex",
    "nomni.xexp", "nomnifwk.xexp", "nomnifwm.xexp", "secdata.bin", "segoexbox-light.xtt", "signin.xex",
    "updater.xex", "vk.xex", "xam.xex", "xenonclatin.xtt", "xenonclatin.xttp", "xenonjklatin.xtt",
    "xenonjklatin.xttp", "ximecore.xex", "ximedic.xex", "ximedic.xexp"};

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

std::string sha256_hex(std::span<const u8> data) {
    std::string text;
    constexpr char digits[] = "0123456789abcdef";
    for (const u8 b : sha256(data)) text += digits[b >> 4], text += digits[b & 0xf];
    return text;
}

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
