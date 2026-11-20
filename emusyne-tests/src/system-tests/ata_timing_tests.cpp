#include "component/misc/ata/ata_timing.h"

#include <cstdio>
#include <cstdlib>

// The drive model against its specification: IBM Deskstar 40GV (5400 RPM) and 75GXP (7200 RPM),
// S07-4778-01. The spec quotes "typical" as 105% of its formula T; these compare against T.
namespace {
int failures = 0;
void require(bool valid, const char *drive, const char *message) {
    if (!valid) {
        std::fprintf(stderr, "ata-timing %s: %s\n", drive, message);
        ++failures;
    }
}

bool near(double value, double expected, double tolerance) {
    return value >= expected * (1 - tolerance) && value <= expected * (1 + tolerance);
}

struct random_stream {
    std::uint64_t state;
    std::uint64_t next() {
        state = state * 6364136223846793005ull + 1442695040888963407ull;
        return state >> 11;
    }
};
constexpr std::uint8_t pio4 = 0x0c, mwdma2 = 0x22;

void check(const ATA::disk_profile &profile) {
    const bool fast = profile.rpm == 7200;
    const char *name = fast ? "7200rpm" : "5400rpm";
    // The family's smallest configuration, every cylinder allocated.
    std::uint64_t sectors = 0;
    for (std::uint32_t z = 0; z < profile.zone_count; ++z) {
        const std::uint32_t end = z + 1 < profile.zone_count ? profile.zones[z + 1].first_cylinder
                                                              : profile.cylinders;
        sectors += std::uint64_t(end - profile.zones[z].first_cylinder) * profile.heads *
                   profile.zones[z].sectors_per_track;
    }
    ATA::disk_timing disk(sectors, profile);

    // Average seek, the spec's weighting of every seek length: 8.2 / 9.2 ms.
    double weighted = 0, weights = 0;
    for (std::uint64_t n = 1; n < profile.cylinders; n += 7) {
        const double w = double(profile.cylinders - n);
        weighted += w * double(disk.seek_ns(n, false));
        weights += w;
    }
    require(near(weighted / weights / 1e6, fast ? 8.2 : 9.2, 0.05), name,
            "average read seek must match the specification");
    require(disk.seek_ns(1, false) == profile.read_track_seek_ns &&
                disk.seek_ns(profile.cylinders - 1, false) == profile.read_full_stroke_ns,
            name, "the seek curve must pass through track-to-track and full stroke");

    // Random reads, 4096 single-sector commands: T = overhead + seek + latency + transfer,
    // 55 s / 65 s typical for the batch (T = typical / 1.05).
    random_stream random{fast ? 7u : 11u};
    std::uint64_t now = 1'000'000'000, total = 0;
    for (int n = 0; n < 4096; ++n) {
        const std::uint64_t delay = disk.phase_delay_ns(now, random.next() % sectors, 0, 1, false,
                                                        mwdma2, true);
        total += delay;
        now += delay + 1'000'000 + random.next() % 7'000'000; // idle, at an arbitrary angle
    }
    require(near(double(total) / 1e9, (fast ? 55.0 : 65.0) / 1.05, 0.05), name,
            "random reads must take the specification's time");

    // Sequential: 16 MiB from the outer zone in 128 commands, the host keeping up (0.48 s / 0.57 s
    // typical): the look-ahead stream carries each command into the next.
    disk.reset(sectors);
    now = 0;
    std::uint64_t lba = 0;
    for (int command = 0; command < 128; ++command)
        for (std::uint32_t i = 0; i < 256; ++i, ++lba)
            now += disk.phase_delay_ns(now, lba, i, 256, false, mwdma2, true);
    require(near(double(now) / 1e9, (fast ? 0.48 : 0.57) / 1.05, 0.05), name,
            "sequential reads must sustain the specification's rate");

    // Look-ahead: sectors after a read are in the buffer a moment later.
    disk.reset(sectors);
    const std::uint64_t first = disk.phase_delay_ns(0, 100'000, 0, 1, false, pio4, true);
    const std::uint64_t later = disk.phase_delay_ns(first + 5'000'000, 100'008, 0, 1, false, pio4, true);
    require(later == profile.read_hit_overhead_ns, name,
            "look-ahead must have read the next sectors into the buffer");

    // Two interleaved sequential streams keep a segment each: the second pass over each is served
    // from the buffer (one window alone would seek back and forth every time).
    disk.reset(sectors);
    now = 0;
    for (int pass = 0; pass < 2; ++pass)
        for (std::uint64_t base : {std::uint64_t{2'000'000}, std::uint64_t{9'000'000}})
            for (std::uint32_t i = 0; i < 8; ++i)
                now += disk.phase_delay_ns(now, base + pass * 8 + i, i, 8, false, pio4, true) +
                       (i == 7 ? 3'000'000 : 0);
    require(disk.counters.read_cache_hit_commands == 2, name,
            "interleaved streams must each keep their look-ahead segment");

    // Write-back: a write completes once its data is in the buffer; the mechanism writes it
    // while the drive is idle, and a read of it meanwhile comes from the buffer.
    disk.reset(sectors);
    std::uint64_t write = 0;
    for (std::uint32_t i = 0; i < 16; ++i)
        write += disk.phase_delay_ns(write, 500'000 + i, i, 16, true, mwdma2);
    require(write == profile.write_overhead_ns + 16 * ATA::disk_timing::sector_transfer_ns(mwdma2),
            name, "a cached write must complete at the bus's pace");
    require(disk.counters.drain_ns == 0, name, "nothing is written back before the drive is idle");
    require(disk.phase_delay_ns(write, 500'003, 0, 1, false, pio4, true) ==
                profile.read_hit_overhead_ns,
            name, "a sector awaiting write-back reads from the buffer");
    (void)disk.phase_delay_ns(write + 200'000'000, 40'000, 0, 1, false, pio4, true);
    require(disk.counters.drain_ns > 0, name, "an idle drive writes its cache back");

    // A write larger than the buffer's share waits for write-back to make room.
    disk.reset(sectors);
    std::uint64_t flood = 0;
    for (std::uint32_t i = 0; i < 4 * profile.buffer_sectors; ++i)
        flood += disk.phase_delay_ns(flood, 600'000 + (i % 256) * 4096 + i / 256, 0, 1, true,
                                     mwdma2);
    require(flood > 4 * profile.buffer_sectors * ATA::disk_timing::sector_transfer_ns(mwdma2) * 2,
            name, "a full write buffer must make the host wait");

    // Determinism, and the bus mode moving only the transfer.
    ATA::disk_timing a(sectors, profile), b(sectors, profile), c(sectors, profile);
    random = {3};
    now = 0;
    for (int n = 0; n < 64; ++n) {
        const std::uint64_t target = random.next() % sectors;
        const std::uint64_t da = a.phase_delay_ns(now, target, 0, 1, n & 1, pio4);
        const std::uint64_t db = b.phase_delay_ns(now, target, 0, 1, n & 1, pio4);
        const std::uint64_t dc = c.phase_delay_ns(now, target, 0, 1, n & 1, 0x08);
        require(da == db, name, "identical calls must give identical timing");
        require(dc - da == ATA::disk_timing::sector_transfer_ns(0x08) -
                               ATA::disk_timing::sector_transfer_ns(pio4),
                name, "the bus mode must change only the transfer");
        now += da + 3'000'000;
    }
    require(a.counters.total_scheduled_ns ==
                a.counters.media_wait_ns + a.counters.transfer_ns,
            name, "scheduled delay must reconcile with its components");
    require(disk.phase_delay_ns(0, sectors, 0, 1, false, pio4) == 0, name,
            "an LBA beyond the disk schedules nothing");
}
} // namespace

int main() {
    check(ATA::disk_5400rpm);
    check(ATA::disk_7200rpm);
    if (failures) return 1;
    std::puts("ata-timing: pass");
}
