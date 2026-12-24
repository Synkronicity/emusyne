// The Xbox 360's scanout catcher (system/xbox360/xbox360_flip_catcher.h): which field a flip's picture is for, and when it is
// seen. A 60 Hz field of 16.6 ms: scanout from 1 ms to 16 ms after the field's origin, halfway at 8.5 ms.
#include <cstdio>

#include "system/xbox360/xbox360_flip_catcher.h"

namespace {
using XBOX360::flip_catcher;
constexpr u64 MS = flip_catcher::MILLISECOND, PERIOD = 16 * MS + MS / 2;
int failures = 0;

u64 start_of(u64 n) { return 1000 * PERIOD + n * PERIOD + MS; }
// The field a time is for, as core::field_at gives it: the one whose halfway is the next to come.
flip_catcher::field field_at(u64 now) {
    const u64 half = 7 * MS + MS / 2;
    u64 n = 0;
    while (now >= start_of(n) + half) ++n;
    return {start_of(n), start_of(n) + half, start_of(n + 1)};
}
u64 flip(flip_catcher &c, u64 now, bool handler = false, bool follow = false) { return c.flip(now, field_at(now), handler, follow); }

void check(const char *what, u64 got, u64 want) {
    if (got == want) return;
    ++failures;
    std::printf("FAIL %s: seen at %.3f ms, expected %.3f ms (from field 1000's origin)\n", what, (double(got) - double(1000 * PERIOD)) / double(MS),
                (double(want) - double(1000 * PERIOD)) / double(MS));
}
void check_count(const char *what, u64 got, u64 want) {
    if (got == want) return;
    ++failures;
    std::printf("FAIL %s: %llu, expected %llu\n", what, static_cast<unsigned long long>(got), static_cast<unsigned long long>(want));
}
} // namespace

int main() {
    {
        flip_catcher c;
        check("a flip in the vertical blank is seen as scanout starts", flip(c, start_of(3) - MS / 2), start_of(3));
        check("a second one before scanout takes its place", flip(c, start_of(3) - MS / 4), start_of(3));
        check_count("superseded", c.superseded, 1);
        check("another after scanout starts is the next field's", flip(c, start_of(3) + 2 * MS), start_of(4));
        check("and one more, still", flip(c, start_of(3) + 3 * MS), start_of(4));
        check("one after halfway is the next field's", flip(c, start_of(3) + 9 * MS), start_of(4));
        check("a field with its picture leaves a late flip to the next", flip(c, start_of(4) + MS), start_of(5));
    }
    {
        flip_catcher c;
        check("a field with nothing takes a late flip at once", flip(c, start_of(2) + 3 * MS), start_of(2) + 3 * MS);
        check("but one after halfway is the next field's", flip(c, start_of(6) + 8 * MS), start_of(7));
        check_count("late", c.late, 1);
        check_count("the soft deadline stays for an unsynced game", c.buffer, 0);
    }
    {
        // A game whose handler flips 1.5 ms after scanout starts, every field: moved back until its flips are in time.
        flip_catcher c;
        for (u64 n = 1; n <= 40; ++n) flip(c, start_of(n) + 3 * MS / 2, true);
        check_count("moved back by whole milliseconds until in time", c.buffer, 2 * MS);
        check("then seen on the field's grid", flip(c, start_of(41) + 3 * MS / 2, true), start_of(41) + 2 * MS);
        // Then it stops syncing: back to scanout's start.
        for (u64 n = 42; n <= 90; ++n) flip(c, start_of(n) + 5 * MS, false);
        check_count("back at scanout's start", c.buffer, 0);
        check_count("once", c.resets, 1);
    }
    {
        flip_catcher c;
        for (u64 n = 1; n <= 60; ++n) flip(c, start_of(n) + 7 * MS, true);
        check_count("never past halfway", c.buffer <= 7 * MS + MS / 2, 1);
        flip_catcher rare;
        for (u64 n = 1; n <= 40; ++n) flip(rare, start_of(n) - MS / 2, true);
        flip(rare, start_of(41) + MS, true);
        for (u64 n = 42; n <= 110; ++n) flip(rare, start_of(n) - MS / 2, true);
        flip(rare, start_of(111) + MS, true);
        check_count("one late flip in 60 fields moves nothing", rare.buffer, 0);
    }
    {
        // What a frame's end asks before it shows a surface no flip accounts for.
        flip_catcher c;
        check_count("no picture before a flip", c.has_picture(field_at(start_of(5) - MS / 2)), 0);
        flip(c, start_of(5) - MS / 2);
        check_count("the flip's field has one", c.has_picture(field_at(start_of(5) + MS)), 1);
        check_count("the next has none", c.has_picture(field_at(start_of(6) - MS / 2)), 0);
        flip(c, start_of(5) + 2 * MS); // left to the next field
        check_count("one left to it is its picture", c.has_picture(field_at(start_of(6) - MS / 2)), 1);
        check_count("times gone back (a state loaded) leave none", c.has_picture(field_at(start_of(1) - MS / 2)), 0);
    }
    {
        flip_catcher c;
        check("a variable refresh display shows a flip off the blank at once", flip(c, start_of(3) + 9 * MS, false, true), start_of(3) + 9 * MS);
        check("the handler's still goes by its field", flip(c, start_of(4) - MS / 2, true, true), start_of(4));
        flip(c, start_of(5) + 2 * MS, false, true);
        check_count("a field with a picture shown at once has one", c.has_picture(field_at(start_of(5) + 3 * MS)), 1);
        check_count("the next has none", c.has_picture(field_at(start_of(6) + MS)), 0);
        check("and it takes no field from the handler's flip", flip(c, start_of(5) + 3 * MS, true, true), start_of(5) + 3 * MS);
    }
    std::printf("xbox360-flip-catcher-tests: %s\n", failures ? "FAILED" : "passed");
    return failures ? 1 : 0;
}
