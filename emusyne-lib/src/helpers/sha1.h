#pragma once
#include <array>
#include <span>

#include "helpers/int.h"

// SHA-1 (FIPS 180-4) and HMAC-SHA1 (RFC 2104).
namespace sha1 {

using digest = std::array<u8, 20>;

struct context {
    void update(std::span<const u8> bytes);
    [[nodiscard]] digest finish() const;

    u32 h[5]{0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476, 0xc3d2e1f0};
    u8 block[64]{};
    u32 filled{};
    u64 total{};
};

[[nodiscard]] digest hash(std::span<const u8> bytes);

struct hmac_key {
    explicit hmac_key(std::span<const u8> key);
    // A key known only by SHA-1's state after each of its pad blocks (the padded key XORed with 36h, then 5Ch).
    hmac_key(const std::array<u32, 5> &inner_state, const std::array<u32, 5> &outer_state);
    [[nodiscard]] context start() const { return inner; }
    [[nodiscard]] digest finish(const context &started) const;
    [[nodiscard]] digest sign(std::span<const u8> bytes) const;

    context inner, outer;
};

[[nodiscard]] digest hmac(std::span<const u8> key, std::span<const u8> bytes);

} // namespace sha1
