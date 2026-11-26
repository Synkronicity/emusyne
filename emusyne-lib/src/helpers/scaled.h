#pragma once
#include "int.h"

// (n * by + add) / over. A clock's product fits 64 bits for years once its rate is in lowest terms.
struct scaled_parts { u64 quotient, remainder; };
[[nodiscard]] constexpr scaled_parts scaled(u64 n, u64 by, u64 add, u64 over) {
    u64 product = 0;
    if (!__builtin_mul_overflow(n, by, &product) && !__builtin_add_overflow(product, add, &product)) [[likely]]
        return {product / over, product % over};
    const unsigned __int128 wide = static_cast<unsigned __int128>(n) * by + add;
    return {static_cast<u64>(wide / over), static_cast<u64>(wide % over)};
}
