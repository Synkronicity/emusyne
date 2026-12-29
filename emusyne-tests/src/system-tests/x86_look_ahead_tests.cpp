#include "component/cpu/x86/look_ahead.h"

#include <cstdio>

// The list of a title's units (look_ahead.h): what a play keeps, what the next one takes, and every damaged file refused.
namespace {
using X86::look_ahead;
int failures = 0;
void require(bool valid, const char *message) {
    if (valid) return;
    std::fprintf(stderr, "x86-look-ahead: %s\n", message);
    ++failures;
}

bool same(const look_ahead::place &a, u32 linear, u32 check, u32 frame) {
    return a.linear == linear && a.check == check && a.frame == frame;
}

std::vector<u8> first_play() {
    look_ahead a;
    a.met_in_play({0x3000, 3, 40});
    a.met_in_play({0x1000, 1, 5});
    a.met_in_play({0x2000, 2, 5});
    return a.give();
}

void keeps_and_takes() {
    require(look_ahead{}.give().empty(), "a play that met nothing gives no file");
    const std::vector<u8> file = first_play();
    look_ahead b;
    require(b.take(file.data(), file.size()) && b.given.size() == 3 && b.waiting(), "a file given is taken");
    require(same(b.given[0], 0x1000, 1, 5) && same(b.given[1], 0x2000, 2, 5) && same(b.given[2], 0x3000, 3, 40),
            "places stand by frame, those of one frame in the order met");
    require(b.give().empty(), "a play that met nothing new leaves the file alone");

    b.met_in_play({0x1000, 1, 9});    // known: keeps its first frame
    b.met_in_play({0x1000, 7, 20});   // other code at the same address
    b.met_in_play({0x4000, 4, 6});
    const std::vector<u8> merged = b.give();
    look_ahead c;
    require(c.take(merged.data(), merged.size()) && c.given.size() == 5, "both plays' places, each once");
    require(same(c.given[0], 0x1000, 1, 5) && same(c.given[2], 0x4000, 4, 6) && same(c.given[3], 0x1000, 7, 20) &&
                same(c.given[4], 0x3000, 3, 40), "the new ones stand among the old by frame");
}

void refuses_damage() {
    const std::vector<u8> file = first_play();
    for (size_t n = 0; n < file.size(); ++n) {
        look_ahead a;
        require(!a.take(file.data(), n) && !a.waiting(), "a file cut short is refused");
    }
    for (size_t n = 0; n < file.size(); ++n) {
        std::vector<u8> bad = file;
        bad[n] ^= 0x10;
        look_ahead a;
        require(!a.take(bad.data(), bad.size()) && a.given.empty(), "a file with one changed byte is refused");
    }
    std::vector<u8> longer = file;
    longer.push_back(0);
    look_ahead a;
    require(!a.take(longer.data(), longer.size()), "a file with bytes after its places is refused");
    look_ahead::header h{look_ahead::file_magic, look_ahead::file_version, ~0u, 0};
    std::vector<u8> huge(sizeof h);
    std::memcpy(huge.data(), &h, sizeof h);
    require(!a.take(huge.data(), huge.size()), "a count beyond the most is refused");
}

void goes_through_again() {
    const std::vector<u8> file = first_play();
    look_ahead a;
    a.take(file.data(), file.size());
    a.later.push_back(a.list[0]);
    a.at = a.list.size();
    a.again();
    require(a.waiting() && a.list.size() == 1 && a.later.empty() && !a.passes, "places without their bytes are tried again");
    a.at = a.list.size();
    a.again();
    require(!a.waiting(), "with nothing left it rests");

    // The image loaded again: what was made is made anew in play.
    a.done.emplace(look_ahead::key({0x3000, 3, 0}), 40);
    for (u32 n = 0; n + 1 < look_ahead::repeats_most; ++n) a.met_in_play({0x3000, 3, 100});
    a.again();
    require(!a.waiting(), "a few units made again do not start it over");
    a.met_in_play({0x3000, 3, 100});
    a.again();
    require(same(a.list[0], 0x3000, 3, 40) && same(a.list[1], 0x1000, 1, 5), "it starts where the game is, then from the front");
    require(a.waiting() && a.passes == 1 && a.list.size() == 3 + look_ahead::repeats_most && a.done.empty(),
            "many do: the whole list, and what this play met");
    a.at = a.list.size();
    a.again();
    require(!a.waiting() && a.passes == 1, "once, not for ever");
}

void keeps_to_its_most() {
    look_ahead a;
    for (u32 n = 0; n < look_ahead::most + 100; ++n) a.met_in_play({n, 0, n});
    require(a.met.size() == look_ahead::most, "a play notes no more than the most");
    const std::vector<u8> file = a.give();
    look_ahead b;
    require(b.take(file.data(), file.size()), "the longest list is taken");
    b.met_in_play({0xffff0000u, 1, 0});
    const std::vector<u8> next = b.give();
    look_ahead c;
    require(c.take(next.data(), next.size()) && c.given.size() == look_ahead::most && c.given[1].linear == 0xffff0000u,
            "a full list drops its last places, not the new early one");
}
} // namespace

int main() {
    keeps_and_takes();
    refuses_damage();
    goes_through_again();
    keeps_to_its_most();
    if (failures) return 1;
    std::puts("x86-look-ahead: pass");
}
