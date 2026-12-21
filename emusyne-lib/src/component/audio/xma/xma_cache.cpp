// Decoded XMA frames kept (xma_cache.h).
#include "xma_cache.h"

#include <cstring>

#define XXH_INLINE_ALL
#include "vendor/xxhash/xxhash.h"

namespace XMA {
namespace {

key128 from(XXH128_hash_t h) { return {h.low64, h.high64}; }

} // namespace

key128 frame_key(const u8 *bits, u32 length, u32 rate, u32 channels, const key128 &state) {
    // The frame's whole bytes, its last partial byte masked to its own bits.
    const u32 whole = length / 8, extra = length % 8;
    XXH3_state_t s;
    XXH3_128bits_reset(&s);
    XXH3_128bits_update(&s, bits, whole);
    const u8 last = extra ? static_cast<u8>(bits[whole] & (0xff00u >> extra)) : 0;
    const u32 fields[4] = {length, rate, channels, static_cast<u32>(last)};
    XXH3_128bits_update(&s, fields, sizeof fields);
    XXH3_128bits_update(&s, &state, sizeof state);
    return from(XXH3_128bits_digest(&s));
}

key128 state_key(const stream::carry &carry) {
    key128 k = from(XXH3_128bits(&carry, sizeof carry));
    if (k == CLEAR_STATE) k.lo = 1; // never the cleared stream's
    return k;
}

std::shared_ptr<const cache::entry> cache::find(const key128 &key) {
    const std::lock_guard held(lock);
    ++tally.lookups;
    const auto at = index.find(key);
    if (at == index.end()) {
        ++tally.misses;
        return nullptr;
    }
    ++tally.hits;
    order.splice(order.begin(), order, at->second);
    return at->second->second;
}

void cache::insert(const key128 &key, std::shared_ptr<const entry> e) {
    const std::lock_guard held(lock);
    if (index.count(key)) return; // another thread decoded the same frame: the same bytes
    const size_t size = size_of(*e);
    if (size > limit) return;
    order.emplace_front(key, std::move(e));
    index[key] = order.begin();
    bytes += size;
    ++tally.inserts;
    while (bytes > limit && !order.empty()) {
        bytes -= size_of(*order.back().second);
        index.erase(order.back().first);
        order.pop_back();
        ++tally.evictions;
    }
}

void cache::clear() {
    const std::lock_guard held(lock);
    order.clear();
    index.clear();
    bytes = 0;
}

cache::counts cache::stats() {
    const std::lock_guard held(lock);
    counts c = tally;
    c.entries = index.size();
    c.bytes = bytes;
    return c;
}

} // namespace XMA
