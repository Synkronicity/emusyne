// DYNAMIC::clock's grid of frame boundaries: boundary n is due at the epoch plus n frames, whatever
// a host display did to the ones before.
#include <algorithm>
#include <atomic>
#include <cstdio>
#include "component/timing/dynamic_clock.h"

namespace {
unsigned failures = 0;
void check(bool ok, const char *what) {
    if (!ok) { ++failures; std::printf("FAIL %s\n", what); }
}

// A minute of boundaries against a display refreshing every `period` ns, its stamps `jitter` ns
// off by turns: the last one is due within a refresh of the epoch plus 3600 frames.
void minute(const char *name, u64 period, u64 jitter) {
    constexpr u64 hz = 1'000'000'000, frames = 3600;
    DYNAMIC::clock clock;
    clock.configure(hz, hz, hz / 60, 60, 1);
    std::atomic<u64> refresh{0}, refresh_period{period};
    if (period) {
        clock.display_refresh = &refresh;
        clock.display_period = &refresh_period;
    }
    const u64 epoch = 5'000'000;
    if (period) refresh = epoch / period * period;
    clock.anchor(epoch, 0);
    u64 shortest = ~u64{0}, longest = 0, last = clock.target_counter;
    for (u64 n = 1; n < frames; ++n) {
        const u64 now = clock.target_counter;
        if (period) {
            u64 stamp = now / period * period;
            if (jitter && stamp >= jitter) stamp = n & 1 ? stamp + jitter : stamp - jitter;
            refresh = stamp;
        }
        clock.advance(now);
        const u64 gap = clock.target_counter - last;
        shortest = std::min(shortest, gap);
        longest = std::max(longest, gap);
        last = clock.target_counter;
    }
    const u64 due = epoch + 60 * hz;
    const u64 off = last > due ? last - due : due - last;
    std::printf("%s: boundary %llu at %.3f s (due %.3f s), frames %.2f..%.2f ms\n", name,
                (unsigned long long)frames, double(last - epoch) / 1e9, double(due - epoch) / 1e9,
                double(shortest) / 1e6, double(longest) / 1e6);
    check(clock.boundaries == frames - 1, "every boundary is passed once");
    check(off <= std::max<u64>(period, 1'000) + jitter, name);
}

// Host work charged to a slice (charge) lets the next slice start see board time past the boundary the
// clock heads for, when the display's refresh puts that boundary late: the clock anchors there and keeps a
// frame ahead of it, its segment never ending behind its anchor.
void charged_slices(const char *name, u64 period) {
    constexpr u64 hz = 1'000'000'000;
    for (u64 gap = 1'000'000; gap < 30'000'000; gap += 500'000) {
        DYNAMIC::clock clock;
        clock.configure(hz, hz, hz / 60, 60, 1);
        std::atomic<u64> refresh{0}, refresh_period{period};
        clock.display_refresh = &refresh;
        clock.display_period = &refresh_period;
        u64 now = 5'000'000;
        refresh = now / period * period;
        clock.anchor(now, 0);
        clock.slice_begins(now);
        for (int s = 0; s < 200; ++s) {
            now += 3'000'000;
            refresh = now / period * period;
            clock.slice_ends(now);
            const u64 began = now;
            now += s % 3 == 0 ? gap : 200'000;
            refresh = now / period * period;
            clock.charge(began, now);
            clock.slice_begins(now);
            if (clock.segment_end_board < clock.anchor_board || clock.target_board <= clock.anchor_board) {
                check(false, name);
                return;
            }
        }
    }
}
}

int main() {
    minute("no display", 0, 0);
    minute("60 Hz display, stamps 0.4 ms off by turns", 16'666'667, 400'000);
    minute("57.5 Hz display", 17'391'304, 0);
    minute("120 Hz display", 8'333'333, 0);
    charged_slices("charged slices against a 57.5 Hz display keep the clock's target ahead of its anchor", 17'391'304);
    charged_slices("charged slices against a 62.5 Hz display keep the clock's target ahead of its anchor", 16'000'000);
    std::printf("dynamic grid: %u failures\n", failures);
    return failures ? 1 : 0;
}
