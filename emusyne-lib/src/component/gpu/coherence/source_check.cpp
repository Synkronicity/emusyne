#include "source_check.h"
#include <algorithm>
#include <cstring>
#if defined(__x86_64__)
#include <immintrin.h>
#endif

namespace coherence {
#if defined(__x86_64__) && defined(__clang__)
namespace {
__attribute__((target("avx2"), always_inline)) inline __m256i hash_step(__m256i acc, __m256i data, __m256i key) {
    const __m256i keyed = _mm256_xor_si256(data, key);
    const __m256i product = _mm256_mul_epu32(keyed, _mm256_srli_epi64(keyed, 32));
    return _mm256_add_epi64(_mm256_add_epi64(acc, product), _mm256_shuffle_epi32(data, 0x4e));
}

__attribute__((target("avx2"))) u64 hash_memory_avx2(const u8 *p, u64 bytes, u64 hash) {
    const __m256i key0 = _mm256_set_epi64x(0x1cad21f72c81017cll, 0xbe4ba423396cfeb8ll, 0xdb979083e96dd4dell, 0x1f67b3b7a4a44072ll);
    const __m256i key1 = _mm256_set_epi64x(0x78e5c0cc4ee679cbll, 0x2172ffcc7dd05a82ll, 0x8e2443f7744608b8ll, 0x4c263a81e69035e0ll);
    const __m256i key2 = _mm256_set_epi64x(0xcb00c391bb52283cll, 0xa32e531b8b65d088ll, 0x4ef90da297486471ll, 0xd8acdea946ef1938ll);
    const __m256i key3 = _mm256_set_epi64x(0x3f349ce33f76faa8ll, 0x1d4f0bc7c7bbdcf9ll, 0x3159b4cd4be0518all, 0x647378d9c97e9fc8ll);
    const __m256i seed = _mm256_set1_epi64x(static_cast<long long>(hash ^ 0x9e3779b97f4a7c15ull));
    __m256i acc0 = _mm256_xor_si256(seed, key0), acc1 = _mm256_xor_si256(seed, key1);
    __m256i acc2 = _mm256_xor_si256(seed, key2), acc3 = _mm256_xor_si256(seed, key3);
    u64 i = 0;
    for (; i + 128 <= bytes; i += 128) {
        acc0 = hash_step(acc0, _mm256_loadu_si256(reinterpret_cast<const __m256i *>(p + i)), key0);
        acc1 = hash_step(acc1, _mm256_loadu_si256(reinterpret_cast<const __m256i *>(p + i + 32)), key1);
        acc2 = hash_step(acc2, _mm256_loadu_si256(reinterpret_cast<const __m256i *>(p + i + 64)), key2);
        acc3 = hash_step(acc3, _mm256_loadu_si256(reinterpret_cast<const __m256i *>(p + i + 96)), key3);
    }
    alignas(32) u64 lanes[16];
    _mm256_store_si256(reinterpret_cast<__m256i *>(lanes), acc0);
    _mm256_store_si256(reinterpret_cast<__m256i *>(lanes + 4), acc1);
    _mm256_store_si256(reinterpret_cast<__m256i *>(lanes + 8), acc2);
    _mm256_store_si256(reinterpret_cast<__m256i *>(lanes + 12), acc3);
    constexpr u64 prime = 0x100000001b3ull;
    u64 h = bytes * 0x9e3779b97f4a7c15ull;
    for (u64 lane : lanes) { h = (h ^ lane) * prime; h ^= h >> 29; }
    for (; i + 8 <= bytes; i += 8) {
        u64 word;
        std::memcpy(&word, p + i, 8);
        h = (h ^ word) * prime;
        h ^= h >> 29;
    }
    for (; i < bytes; ++i) h = (h ^ p[i]) * prime;
    return h;
}

const bool have_avx2 = (__builtin_cpu_init(), __builtin_cpu_supports("avx2"));
}
#endif
u64 hash_memory(const u8 *memory, u64 memory_size, u64 offset, u64 bytes, u64 hash) {
    if (offset >= memory_size) return hash;
    bytes = std::min(bytes, memory_size - offset);
    const u8 *p = memory + offset;
#if defined(__x86_64__) && defined(__clang__)
    if (have_avx2 && bytes >= 128) return hash_memory_avx2(p, bytes, hash);
#endif
    constexpr u64 prime = 0x100000001b3ull;
    const auto step = [](u64 h, u64 word) {
        h = (h ^ word) * prime;
        return h ^ (h >> 29);
    };
    constexpr i32 chains = 16;
    u64 lanes[chains];
    for (i32 k = 0; k < chains; ++k) lanes[k] = hash ^ (0x9e3779b97f4a7c15ull * static_cast<u64>(k + 1));
    u64 i = 0;
    for (; i + 8 * chains <= bytes; i += 8 * chains) {
        u64 words[chains];
        std::memcpy(words, p + i, sizeof words);
        for (i32 k = 0; k < chains; ++k) lanes[k] = step(lanes[k], words[k]);
    }
    hash = lanes[0];
    for (i32 k = 1; k < chains; ++k) hash = step(hash, lanes[k]);
    for (; i + 8 <= bytes; i += 8) {
        u64 word;
        std::memcpy(&word, p + i, 8);
        hash = step(hash, word);
    }
    for (; i < bytes; ++i) hash = (hash ^ p[i]) * prime;
    return hash;
}
}
