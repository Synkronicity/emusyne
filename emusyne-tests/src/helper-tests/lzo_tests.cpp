// LZO1X unpacking (helpers/lzo.h) on streams written out by hand, one for each kind of instruction.
#include <cstdio>
#include <string>
#include <vector>

#include "helpers/lzo.h"

namespace {

int failures = 0;

void check(bool ok, const char *what) {
    if (ok) return;
    ++failures;
    std::printf("FAIL: %s\n", what);
}

using bytes = std::vector<u8>;

bool makes(const bytes &in, const std::string &expected) {
    bytes out(expected.size());
    return lzo1x::unpack(in, out) && std::equal(out.begin(), out.end(), expected.begin());
}

// 4 literals; 4 bytes from 4 back; a run of 5 literals; 5 bytes from 5 back and 1 literal; 2 bytes from 1 back; the end mark.
const bytes BRIEF{0x15, 'a', 'b', 'c', 'd', 0x6c, 0x00, 0x02, 'h', 'e', 'l', 'l', 'o', 0x23, 0x11, 0x00, 'x', 0x00, 0x00, 0x11, 0x00, 0x00};
const std::string BRIEF_TEXT = "abcdabcdhellohelloxxx";

}

int main() {
    check(makes(BRIEF, BRIEF_TEXT), "literals and matches of each near kind");
    {
        bytes out(BRIEF_TEXT.size() + 1);
        check(!lzo1x::unpack(BRIEF, out), "a block that makes less than asked is refused");
        out.resize(BRIEF_TEXT.size() - 1);
        check(!lzo1x::unpack(BRIEF, out), "a block that makes more than asked is refused");
        out.resize(BRIEF_TEXT.size());
        check(!lzo1x::unpack(std::span(BRIEF).first(BRIEF.size() - 3), out), "a block without its end mark is refused");
    }
    {
        // A run of 300 literals (its length in three bytes), 42 bytes from 300 back (a length in two), 3 bytes from 2,049 back
        // behind a run of 2,100, and 6 bytes from 16,385 back behind a run of 16,000.
        bytes in{0x00, 0x00, 27};
        std::string text;
        const auto run = [&](size_t n) {
            for (size_t i = 0; i < n; ++i) {
                const char c = static_cast<char>('A' + (text.size() * 7 + text.size() / 13) % 53);
                text.push_back(c), in.push_back(static_cast<u8>(c));
            }
        };
        const auto copy = [&](size_t distance, size_t n) {
            for (size_t i = 0; i < n; ++i) text.push_back(text[text.size() - distance]);
        };
        run(300);
        in.insert(in.end(), {0x20, 9, static_cast<u8>((299 & 63) << 2), static_cast<u8>(299 >> 6)});
        copy(300, 42);
        // (2,100 - 3 = 255 * 8 + 15 + 42.)
        in.insert(in.end(), {0x00, 0, 0, 0, 0, 0, 0, 0, 0, 42});
        run(2100);
        in.insert(in.end(), {0x00, 0x00});
        copy(2049, 3);
        // (16,000 - 3 = 255 * 62 + 15 + 172.)
        in.push_back(0x00);
        in.insert(in.end(), 62, 0);
        in.push_back(172);
        run(16000);
        in.insert(in.end(), {0x14, static_cast<u8>(1 << 2), 0x00});
        copy(16385, 6);
        in.insert(in.end(), {0x11, 0x00, 0x00});
        check(makes(in, text), "long runs, long lengths and the far matches");
        in[in.size() - 6] = static_cast<u8>(0x14 | 8); // from 32 KB further back than there is
        check(!makes(in, text), "a match from before the block's start is refused");
    }
    check(!makes({}, ""), "no bytes are no block");
    check(makes({0x11, 0x00, 0x00}, ""), "the end mark alone makes nothing");
    if (!failures) std::printf("lzo: all passed\n");
    return failures != 0;
}
