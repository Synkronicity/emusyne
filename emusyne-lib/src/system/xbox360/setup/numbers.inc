namespace {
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

std::string sha256_hex(std::span<const u8> data) {
    std::string text;
    constexpr char digits[] = "0123456789abcdef";
    for (const u8 b : sha256(data)) text += digits[b >> 4], text += digits[b & 0xf];
    return text;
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

constexpr u32 RSA_EXPONENT = 0x10001;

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
} // namespace
