#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>
#include <sstream>
#include <vector>
#define XXH_INLINE_ALL
#define XXH_VECTOR XXH_SSE2
#include "vendor/xxhash.h"
#include "vendor/wyhash.h"
#include "vendor/mir/mir-hash.h"
static uint16_t read16le(const uint8_t *p) { uint16_t x; memcpy(&x, p, 2); return x; }
static uint32_t read32le(const uint8_t *p) { uint32_t x; memcpy(&x, p, 4); return x; }
static uint64_t read64le(const uint8_t *p) { uint64_t x; memcpy(&x, p, 8); return x; }
#define BUILDING_CRC_CLMUL 64
#include "vendor/crc_x86_clmul.h"
#include "vendor/crc64_table_le.h"
using Hash = uint64_t (*)(const uint8_t *, size_t);
using Clock = std::chrono::steady_clock;
#define NOINLINE __attribute__((noinline))
NOINLINE uint64_t fnv64(const uint8_t *p, size_t n) { uint64_t h = 14695981039346656037ull; for (size_t i = 0; i < n; ++i) h = (h ^ p[i]) * 1099511628211ull; return h; }
NOINLINE uint64_t xxh64(const uint8_t *p, size_t n) { return XXH64(p, n, 0); }
NOINLINE uint64_t xxh3(const uint8_t *p, size_t n) { return XXH3_64bits(p, n); }
NOINLINE uint64_t wy(const uint8_t *p, size_t n) { return wyhash(p, n, 0, _wyp); }
NOINLINE uint64_t mir(const uint8_t *p, size_t n) { return mir_hash(p, n, 0); }
NOINLINE uint64_t crc(const uint8_t *p, size_t n) { return crc64_arch_optimized(p, n, 0); }
uint64_t crc_byte_update(uint64_t crc, const uint8_t *p, size_t n) { crc = ~crc; while (n--) crc = lzma_crc64_table[0][*p++ ^ (crc & 255)] ^ (crc >> 8); return ~crc; }
NOINLINE uint64_t crc_table(const uint8_t *p, size_t n) { return crc_byte_update(0, p, n); }
const Hash hashes[]{fnv64, xxh64, xxh3, wy, mir, crc, crc_table};
const char *names[]{"fnv64", "xxh64", "xxh3-sse2", "wyhash", "mir-hash", "crc64-clmul", "crc64-byte-table"};
volatile uint64_t sink;
uint32_t next(uint32_t &r) { r ^= r << 13; r ^= r >> 17; r ^= r << 5; return r; }
uint64_t crc_reference(const uint8_t *p, size_t n) { uint64_t h = ~0ull; while (n--) { h ^= *p++; for (int b = 0; b < 8; ++b) h = (h >> 1) ^ (0xc96c5795d7870f42ull & (0ull - (h & 1))); } return ~h; }

NOINLINE uint64_t streaming(unsigned method, const uint8_t *p, size_t n, size_t chunk) {
 if (method == 0) return fnv64(p, n);
 if (method == 1) { XXH64_state_t s; XXH64_reset(&s, 0); for (size_t i = 0; i < n; i += chunk) XXH64_update(&s, p + i, std::min(chunk, n - i)); return XXH64_digest(&s); }
 if (method == 2) { XXH3_state_t s; XXH3_INITSTATE(&s); XXH3_64bits_reset(&s); for (size_t i = 0; i < n; i += chunk) XXH3_64bits_update(&s, p + i, std::min(chunk, n - i)); return XXH3_64bits_digest(&s); }
 if (method == 5) { uint64_t h = 0; for (size_t i = 0; i < n; i += chunk) h = crc64_arch_optimized(p + i, std::min(chunk, n - i), h); return h; }
 return crc_byte_update(0, p, n);
}

int tests() {
 unsigned checks = 0; std::vector<uint8_t> bytes(8192), copy(8192); uint32_t random = 83;
 for (auto &b : bytes) b = uint8_t(next(random));
 auto expect = [&](bool ok, const char *what) {++checks;if (!ok){fprintf(stderr,"FAIL %s check=%u\n",what,checks);exit(2);} };
 expect(xxh64(bytes.data(), 0) == 0xef46db3751d8e999ull, "XXH64 empty vector");
 expect(xxh3(bytes.data(), 0) == 0x2d06800538d394c2ull, "XXH3 empty vector");
 expect(crc((const uint8_t *)"123456789", 9) == 0x995dc9bbdf1939faull, "CRC64/XZ check vector");
 auto *pages = (uint8_t *)VirtualAlloc(nullptr, 12288, MEM_RESERVE, PAGE_NOACCESS);
 expect(pages != nullptr, "guard reservation");
 auto *page = (uint8_t *)VirtualAlloc(pages + 4096, 4096, MEM_COMMIT, PAGE_READWRITE);
 expect(page != nullptr, "guard commit");
 for (size_t n = 0; n <= 4096; ++n) {
  memcpy(page + 4096 - n, bytes.data(), n);
  for (unsigned a = 0; a < 7; ++a) expect(hashes[a](page + 4096 - n, n) == hashes[a](bytes.data(), n), "page-end/alignment");
  if (n <= 256 || !(n & 127)) {
   expect(crc(bytes.data(), n) == crc_reference(bytes.data(), n), "CRC independent bit reference");
   for (unsigned method : {1u, 2u, 5u, 6u}) for (size_t chunk : {1u, 7u, 15u, 64u}) expect(streaming(method, bytes.data(), n, chunk) == hashes[method](bytes.data(), n), "stream partitions");
  }
 }
 for (size_t n = 0; n <= 4096; ++n) { memcpy(page, bytes.data(), n); for (unsigned a = 0; a < 7; ++a) expect(hashes[a](page, n) == hashes[a](bytes.data(), n), "page-start"); }
 VirtualFree(pages, 0, MEM_RELEASE);
 for (size_t n : {1u, 3u, 8u, 10u, 15u, 16u, 28u, 32u, 64u, 89u, 128u, 256u}) for (unsigned a = 0; a < 7; ++a) {
  const uint64_t h = hashes[a](bytes.data(), n);
  for (unsigned off = 0; off < 32; ++off) { memcpy(copy.data() + off, bytes.data(), n); expect(hashes[a](copy.data() + off, n) == h, "alignment independence"); }
  for (size_t bit = 0; bit < n * 8; ++bit) { bytes[bit / 8] ^= uint8_t(1u << (bit & 7)); expect(hashes[a](bytes.data(), n) != h, "single-bit mutation"); bytes[bit / 8] ^= uint8_t(1u << (bit & 7)); }
 }
 fprintf(stderr, "PASS checks=%u; alignments, guarded pages, mutations, published empty/check vectors, streaming partitions\n", checks);
 return 0;
}

struct Probe { size_t offset, length; };
void report(const char *kind, size_t working, const char *length, const char *name, std::vector<double> values) { std::sort(values.begin(), values.end()); printf("%s,%zu,%s,%s,%.3f,%.3f,%.3f\n", kind, working, length, name, values[values.size() / 2], values[1], values[values.size() - 2]); fflush(stdout); }

void bench(const std::vector<size_t> &observed) {
 puts("kind,working_bytes,block_bytes,algorithm,median_ns,p20_ns,p80_ns");
 SetThreadAffinityMask(GetCurrentThread(), DWORD_PTR(1) << 4);
 for (size_t working : {size_t(64 << 10), size_t(4 << 20), size_t(64 << 20)}) {
  std::vector<uint8_t> data(working + 4096); uint32_t r = 0x8972;
  for (auto &b : data) b = uint8_t(next(r));
  for (size_t length : {0u, 8u, 10u, 16u, 28u, 32u, 64u, 89u, 128u, 256u, 1024u, 4096u}) {
   const size_t probe_count = std::max<size_t>(8192, working / 64);
   std::vector<Probe> probes(probe_count); for (auto &p : probes) { p.offset = next(r) & (working - 1); p.length = length ? length : observed[next(r) % observed.size()]; }
   std::array<std::vector<double>, 7> times;
   const unsigned loops = length >= 1024 ? 10000 : 150000;
   for (unsigned trial = 0; trial < 7; ++trial) for (unsigned order = 0; order < 7; ++order) {
    unsigned a = (order + trial) % 7; Hash volatile call = hashes[a]; uint64_t result = 0;
    for (unsigned k = 0; k < 8192; ++k) result ^= call(data.data() + probes[k].offset, probes[k].length);
    auto start = Clock::now(); for (unsigned k = 0; k < loops; ++k) { const auto &p = probes[(k + trial * loops) & (probe_count - 1)]; result ^= call(data.data() + p.offset, p.length); } auto stop = Clock::now(); sink = result;
    times[a].push_back(std::chrono::duration<double, std::nano>(stop - start).count() / loops);
   }
   for (unsigned a = 0; a < 7; ++a) { auto label = length ? std::to_string(length) : "observed"; report("validation", working, label.c_str(), names[a], times[a]); }
  }
 }
 std::array<uint8_t, 4096> data{}; for (size_t i = 0; i < data.size(); ++i) data[i] = uint8_t(i * 173 + i / 13);
 for (size_t length : {8u, 10u, 16u, 28u, 32u, 64u, 89u, 128u, 256u, 1024u}) for (size_t chunk : {1u, 7u, 15u}) {
  std::array<std::vector<double>, 7> times; const unsigned methods[]{0, 1, 2, 5, 6};
  for (unsigned trial = 0; trial < 7; ++trial) for (unsigned order = 0; order < 5; ++order) { unsigned a = methods[(order + trial) % 5]; uint64_t result = 0; const unsigned loops = length >= 256 ? 5000 : 30000;
   auto start = Clock::now(); for (unsigned k = 0; k < loops; ++k) { data[0] = uint8_t(k); result ^= streaming(a, data.data(), length, chunk); } auto stop = Clock::now(); sink = result;
   times[a].push_back(std::chrono::duration<double, std::nano>(stop - start).count() / loops);
  }
  for (unsigned a : methods) { auto kind = "decode-chunk-" + std::to_string(chunk); auto label = std::to_string(length); report(kind.c_str(), data.size(), label.c_str(), names[a], times[a]); }
 }
}

NOINLINE uint64_t stream_plan(unsigned method, const uint8_t *p, const std::vector<size_t> &plan, size_t bytes) {
 if (method == 0) return fnv64(p, bytes);
 if (method == 1) { XXH64_state_t s; XXH64_reset(&s, 0); for (size_t n : plan) { XXH64_update(&s, p, n); p += n; } return XXH64_digest(&s); }
 if (method == 2) { XXH3_state_t s; XXH3_INITSTATE(&s); XXH3_64bits_reset(&s); for (size_t n : plan) { XXH3_64bits_update(&s, p, n); p += n; } return XXH3_64bits_digest(&s); }
 if (method == 5) { uint64_t h = 0; for (size_t n : plan) { h = crc64_arch_optimized(p, n, h); p += n; } return h; }
 return crc_byte_update(0, p, bytes);
}

void bench_plans(const char *filename) {
 std::ifstream file(filename); std::string line; std::vector<std::vector<size_t>> plans; std::vector<size_t> lengths;
 while (std::getline(file, line)) { std::istringstream in(line); size_t n, total = 0; std::vector<size_t> p; while (in >> n) { p.push_back(n); total += n; } if (total && total <= 4096) { plans.push_back(p); lengths.push_back(total); } }
 if (plans.empty()) exit(5);
 std::array<uint8_t, 4096> data; uint32_t r = 389; for (auto &b : data) b = uint8_t(next(r));
 const unsigned methods[]{0, 1, 2, 5, 6};
 for (size_t k = 0; k < plans.size(); ++k) for (unsigned a : methods) if (stream_plan(a, data.data(), plans[k], lengths[k]) != hashes[a](data.data(), lengths[k])) { fprintf(stderr, "FAIL observed decode partition\n"); exit(6); }
 fprintf(stderr, "PASS observed decode plans=%zu checks=%zu\n", plans.size(), plans.size() * 5);
 std::array<std::vector<double>, 7> times; const unsigned loops = 100000;
 for (unsigned trial = 0; trial < 7; ++trial) for (unsigned order = 0; order < 5; ++order) { unsigned a = methods[(trial + order) % 5]; uint64_t result = 0;
  auto start = Clock::now(); for (unsigned k = 0; k < loops; ++k) { size_t i = k % plans.size(); data[0] = uint8_t(k); result ^= stream_plan(a, data.data(), plans[i], lengths[i]); } auto stop = Clock::now(); sink = result;
  times[a].push_back(std::chrono::duration<double, std::nano>(stop - start).count() / loops);
 }
 for (unsigned a : methods) report("decode-instructions", 4096, "observed", names[a], times[a]);
}

int main(int argc, char **argv) {
 if (!__builtin_cpu_supports("pclmul") || !__builtin_cpu_supports("sse4.1") || !__builtin_cpu_supports("ssse3")) { fprintf(stderr, "CRC CLMUL prerequisites missing\n"); return 3; }
 tests(); if (argc >= 2) { std::ifstream f(argv[1]); std::vector<size_t> lengths; size_t n; while (f >> n) if (n && n <= 4096) lengths.push_back(n); if (lengths.empty()) return 4; bench(lengths); if (argc >= 3) bench_plans(argv[2]); } return 0;
}
