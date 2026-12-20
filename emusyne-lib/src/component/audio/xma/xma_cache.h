#pragma once
// Decoded XMA frames kept, so that a sound played again is not decoded again. Exact by
// construction: a frame's output is a function of its own bits, its stream's sample rate and
// channels, and the decoder's state coming in (stream::carry), and the key is a 128-bit hash of
// all of those; an entry holds the frame's samples as written and the state going out, so a hit
// gives the bytes and the state a decode would. Nothing is keyed by where a frame lies, so a
// guest write to an input buffer cannot serve old samples: the changed bits are another key.
// Bounded in bytes, the least recently used dropped first. Safe to share between threads.
#include <cstddef>
#include <list>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "helpers/int.h"
#include "xma_frame.h"

namespace XMA {

struct key128 {
    u64 lo{}, hi{};
    bool operator==(const key128 &) const = default;
};

// The state of a stream just cleared (no frame decoded since).
inline constexpr key128 CLEAR_STATE{};

// A frame's key: its `length` bits from bit 0 of `bits`, the stream's rate and channels, and
// the identity of the state it is decoded from.
key128 frame_key(const u8 *bits, u32 length, u32 rate, u32 channels, const key128 &state);
// A state's identity: its carry's bytes hashed (never CLEAR_STATE, which a cleared stream has).
key128 state_key(const stream::carry &carry);

struct cache {
    struct entry {
        std::vector<u8> samples; // as the context writes them: 16-bit big-endian, interleaved
        stream::carry state;     // the decoder's state after the frame
        key128 state_id;
    };

    explicit cache(size_t limit_bytes = 128u << 20) : limit(limit_bytes) {}
    // The entry under `key`, or null.
    std::shared_ptr<const entry> find(const key128 &key);
    void insert(const key128 &key, std::shared_ptr<const entry> e);
    void clear();

    struct counts {
        u64 lookups{}, hits{}, misses{}, inserts{}, evictions{}, entries{}, bytes{};
    };
    counts stats();

    size_t limit;

private:
    struct hasher {
        size_t operator()(const key128 &k) const { return static_cast<size_t>(k.lo ^ (k.hi * 0x9e3779b97f4a7c15ull)); }
    };
    using lru_list = std::list<std::pair<key128, std::shared_ptr<const entry>>>;
    std::mutex lock;
    lru_list order; // most recently used first
    std::unordered_map<key128, lru_list::iterator, hasher> index;
    size_t bytes{};
    counts tally{};
    static size_t size_of(const entry &e) { return sizeof(entry) + e.samples.size() + 64; }
};

} // namespace XMA
