// LZX unpacking (helpers/lzx.h) on streams made by hand, one for each kind of block, whole and cut short.
#include <cstdio>
#include <string>
#include <string_view>
#include <vector>

#include "helpers/lzx.h"

namespace {

int failures = 0;

void check(bool ok, const char *what) {
    if (ok) return;
    ++failures;
    std::printf("FAIL: %s\n", what);
}

using bytes = std::vector<u8>;

// Bits from the top of 16-bit little-endian words.
struct bits {
    bytes out;
    u32 word{}, used{};
    void put(u32 value, u32 n) {
        while (n--) {
            word = word << 1 | (value >> n & 1);
            if (++used == 16) out.push_back(static_cast<u8>(word)), out.push_back(static_cast<u8>(word >> 8)), word = used = 0;
        }
    }
    void align() {
        while (used) put(0, 1);
    }
};

void append(bytes &to, std::string_view s) { to.insert(to.end(), s.begin(), s.end()); }

// One frame behind its header: of 32 KB unpacked, or of another size.
bytes frame(const bytes &packed, size_t unpacked) {
    bytes out;
    if (unpacked != 0x8000) out = {0xff, static_cast<u8>(unpacked >> 8), static_cast<u8>(unpacked)};
    out.push_back(static_cast<u8>(packed.size() >> 8)), out.push_back(static_cast<u8>(packed.size()));
    out.insert(out.end(), packed.begin(), packed.end());
    return out;
}

// Code lengths, each written by itself. Their own code: the symbols 0-11 of 4 bits, 12-19 of 5.
void put_lengths(bits &b, const std::vector<u32> &lengths) {
    for (u32 i = 0; i < 20; ++i) b.put(i < 12 ? 4 : 5, 4);
    for (const u32 l : lengths) {
        const u32 s = (17 - l) % 17;
        s < 12 ? b.put(s, 4) : b.put(24 + s - 12, 5);
    }
}

constexpr u32 SLOTS = 30; // of a 32 KB window
constexpr u32 FAR = 256 + 8 * 8 + 1, LAST = 256 + 7, BEFORE = 256 + 8 * 3 + 2, SECOND = 256 + 8 * 1 + 0;
constexpr std::string_view TEXT = "0123456789ABCDEFGHIJ" "123" "456789ABCDEFGHIJ123" "3333" "89";

// TEXT as twenty bytes and four matches: 3 bytes from 19 back, 19 from the last distance (their number by the second code), 4 from
// 1 back, 2 from the distance before the last.
bytes text_block(bool aligned) {
    bits b;
    b.put(0, 1); // no x86 calls translated
    b.put(aligned ? 2 : 1, 3), b.put(static_cast<u32>(TEXT.size()), 24);
    if (aligned)
        for (u32 i = 0; i < 8; ++i) b.put(i == 0 || i == 5, 3); // 0 is the bit 0, 5 the bit 1
    // The bytes with 9 bits, the four matches with 3: canonical, so those come first.
    std::vector<u32> low(256, 9), high(8 * SLOTS, 0), more(249, 0);
    for (const u32 s : {FAR, LAST, BEFORE, SECOND}) high[s - 256] = 3;
    more[0] = more[10] = 1;
    put_lengths(b, low), put_lengths(b, high), put_lengths(b, more);
    for (u32 i = 0; i < 20; ++i) b.put(256 + static_cast<u8>(TEXT[i]), 9);
    b.put(3, 3), aligned ? b.put(1, 1) : b.put(5, 3); // FAR: 16 - 2 + 5
    b.put(0, 3), b.put(1, 1);                         // LAST, and 10 more of its length
    b.put(2, 3);                                      // BEFORE
    b.put(1, 3);                                      // SECOND
    b.align();
    return b.out;
}

bool unpacks(const bytes &in, const bytes &expected) {
    bytes out(expected.size());
    return lzx(15).unpack(in, out) && out == expected;
}

} // namespace

int main() {
    bytes text;
    append(text, TEXT);
    for (const bool aligned : {false, true}) {
        const bytes packed = text_block(aligned);
        check(unpacks(frame(packed, TEXT.size()), text), aligned ? "a block with aligned distances" : "a block of codes");
        // Cut anywhere: behind a header that says so, and behind the whole one's.
        const bytes whole = frame(packed, TEXT.size());
        bytes out(TEXT.size());
        for (size_t n = 0; n < packed.size(); ++n) {
            const bytes shorter(packed.begin(), packed.begin() + static_cast<ptrdiff_t>(n));
            if (lzx(15).unpack(frame(shorter, TEXT.size()), out)) check(false, "a frame cut short is refused"), std::printf("  %zu of %zu bytes\n", n, packed.size());
        }
        for (size_t n = 0; n < whole.size(); ++n)
            check(!lzx(15).unpack(std::span(whole).first(n), out), "a file cut short is refused");
    }
    // Bytes as they are, over two frames; an odd number of them, so a byte lies between them and the next block.
    {
        constexpr size_t FIRST = 0x8000 + 101, REST = 50;
        bytes expected(FIRST + REST);
        for (size_t i = 0; i < expected.size(); ++i) expected[i] = static_cast<u8>(i * 7 + (i >> 8));
        const auto distances = [](bytes &to) {
            for (u32 i = 0; i < 12; ++i) to.push_back(i % 4 ? 0 : 1);
        };
        bits b;
        b.put(0, 1), b.put(3, 3), b.put(FIRST, 24), b.align();
        bytes one = b.out;
        distances(one);
        one.insert(one.end(), expected.begin(), expected.begin() + 0x8000);
        bytes two(expected.begin() + 0x8000, expected.begin() + FIRST);
        two.push_back(0);
        bits next;
        next.put(3, 3), next.put(REST, 24), next.align();
        two.insert(two.end(), next.out.begin(), next.out.end());
        distances(two);
        two.insert(two.end(), expected.begin() + FIRST, expected.end());
        bytes in = frame(one, 0x8000);
        const bytes last = frame(two, expected.size() - 0x8000);
        in.insert(in.end(), last.begin(), last.end());
        check(unpacks(in, expected), "blocks of bytes as they are, over two frames");
        bytes out(expected.size());
        check(!lzx(15).unpack(std::span(in).first(in.size() - 1), out), "the same cut short is refused");
        two.pop_back();
        in = frame(one, 0x8000);
        const bytes shorter = frame(two, expected.size() - 0x8000);
        in.insert(in.end(), shorter.begin(), shorter.end());
        check(!lzx(15).unpack(in, out), "a last frame of bytes cut short is refused");
    }
    {
        bytes out(16);
        bits b;
        b.put(0, 1), b.put(5, 3), b.put(16, 24), b.align();
        b.out.resize(64);
        check(!lzx(15).unpack(frame(b.out, 16), out), "an unknown kind of block is refused");
    }
    if (!failures) std::printf("lzx: all passed\n");
    return failures != 0;
}
