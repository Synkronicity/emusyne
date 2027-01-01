// The 360's disc reader (xbox360_disc_reader.h): reads at once and late, one dropped for another, the end of the disc.
#include <cstdio>
#include <random>

#include "system/xbox360/xbox360_disc_reader.h"

using XBOX360::disc_reader_thread;

namespace {
int failures;
void check(bool good, const char *what) {
    if (good) return;
    ++failures;
    std::fprintf(stderr, "xbox360-disc-reader-tests: failed: %s\n", what);
}

struct arrivals {
    std::atomic<u32> count{};
    static void came(void *context) {
        auto &a = *static_cast<arrivals *>(context);
        a.count.fetch_add(1);
        a.count.notify_all();
    }
    void wait_for(u32 n) {
        for (u32 seen = count.load(); seen < n; seen = count.load()) count.wait(seen);
    }
};

disc_answers finish(disc_reader_thread &reader, std::vector<u8> &out) {
    for (;;)
        if (const disc_answers a = reader.take(out.data(), out.size()); a != DA_started) return a;
        else std::this_thread::yield();
}
} // namespace

int main() {
    std::vector<u8> image(8 << 20);
    std::mt19937 random(360);
    for (u8 &b : image) b = static_cast<u8>(random());
    const auto same = [&](u64 at, const std::vector<u8> &got) { return !std::memcmp(image.data() + at, got.data(), got.size()); };

    arrivals a;
    disc_reader_thread reader;
    reader.open(image.data(), image.size(), &arrivals::came, &a);
    std::vector<u8> out(0x8000);

    check(reader.start(0x12000, out.data(), out.size(), false) == DA_started, "a first read is late");
    a.wait_for(1);
    check(finish(reader, out) == DA_done && same(0x12000, out), "its bytes");
    while (reader.start(0x12800, out.data(), out.size(), false) != DA_done) finish(reader, out);
    check(same(0x12800, out), "the same place again, at once");
    const u64 late = reader.late;
    for (u32 tries = 0; tries < 2000 && reader.start(0x12000 + disc_reader_thread::AHEAD / 2, out.data(), out.size(), false) != DA_done; ++tries)
        finish(reader, out), std::this_thread::sleep_for(std::chrono::milliseconds(1));
    check(same(0x12000 + disc_reader_thread::AHEAD / 2, out), "what follows it, read ahead");
    check(reader.late - late < 2000, "read ahead at all");

    check(reader.start(0x700000, out.data(), out.size(), true) == DA_done && same(0x700000, out), "asked for now");
    check(reader.start(image.size() - 0x7fff, out.data(), out.size(), false) == DA_failed, "past the disc's end");
    std::vector<u8> tail(0x800);
    if (reader.start(image.size() - tail.size(), tail.data(), tail.size(), false) == DA_started) finish(reader, tail);
    check(same(image.size() - tail.size(), tail), "the last sector");

    // Reads dropped for others, of other sizes: the bytes are always the last one's.
    for (u32 n = 0; n < 4000; ++n) {
        const u64 dropped = random() % 0x780, at = random() % 0x780;
        std::vector<u8> first(0x800 * (1 + random() % 40)), second(0x800 * (1 + random() % 40));
        if (n % 64 == 0) reader.open(image.data(), image.size(), &arrivals::came, &a);
        reader.start(dropped * 0x1000, first.data(), first.size(), false);
        const disc_answers got = reader.start(at * 0x1000, second.data(), second.size(), false);
        if (got == DA_started) finish(reader, second);
        if (!same(at * 0x1000, second)) { check(false, "a read after a dropped one"); break; }
    }
    // An image of which a part cannot be read: a read of it fails, late or at once, and what is read ahead into it fails nobody.
    arrivals b;
    reader.open(image.data(), image.size(), &arrivals::came, &b, [](void *, u64 offset, u64 count) { return offset >= 0x300000 || offset + count <= 0x200000; });
    check(reader.start(0x1f8000, out.data(), out.size(), false) == DA_started && finish(reader, out) == DA_done && same(0x1f8000, out), "up to the part that cannot be read");
    check(reader.start(0x1fc000, out.data(), out.size(), false) == DA_started && finish(reader, out) == DA_failed, "into it, late");
    check(reader.start(0x280000, out.data(), out.size(), true) == DA_failed, "in it, now");
    const disc_answers after = reader.start(0x300000, out.data(), out.size(), false); // (at once where it was read ahead)
    check((after == DA_done || (after == DA_started && finish(reader, out) == DA_done)) && same(0x300000, out), "and after it");
    reader.close();
    if (!failures) std::puts("xbox360-disc-reader-tests: passed");
    return failures != 0;
}
