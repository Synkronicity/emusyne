#pragma once

#include <algorithm>
#include <array>
#include <cstdint>

namespace ATA {

struct disk_timing_stats {
    std::uint64_t commands{};
    std::uint64_t read_commands{};
    std::uint64_t write_commands{};
    std::uint64_t read_sectors{};
    std::uint64_t write_sectors{};
    std::uint64_t read_cache_hit_commands{};
    std::uint64_t read_cache_hit_sectors{};
    std::uint64_t seek_ns{};
    std::uint64_t rotation_ns{};
    std::uint64_t media_ns{};
    std::uint64_t drain_ns{};
    std::uint64_t overhead_ns{};
    std::uint64_t media_wait_ns{};
    std::uint64_t transfer_ns{};
    std::uint64_t total_scheduled_ns{};
};

struct disk_zone {
    std::uint32_t first_cylinder;
    std::uint32_t sectors_per_track;
};

struct disk_profile {
    std::uint32_t rpm;
    std::uint32_t heads; // the family's smallest configuration
    std::uint32_t cylinders; // the whole stroke, allocated or not
    std::uint64_t read_track_seek_ns, read_full_stroke_ns; // settled, without overhead
    std::uint64_t write_track_seek_ns, write_full_stroke_ns;
    std::uint64_t head_switch_ns, cylinder_switch_ns;
    std::uint64_t read_miss_overhead_ns, read_hit_overhead_ns, write_overhead_ns;
    std::uint32_t buffer_sectors; // the buffer's share for caching
    std::uint32_t segments;
    std::uint32_t zone_count;
    std::array<disk_zone, 15> zones;
};

// IBM Deskstar 40GV, DTLA-305xxx, and 75GXP, DTLA-307xxx, from "Deskstar 40GV & 75GXP hard disk
// drive specifications", S07-4778-01, March 2000: seek, switch, overhead and zone tables; 380 KB
// and 1916 KB of their 512 KB and 2 MB buffers cache data. The drives segment adaptively.
inline constexpr disk_profile disk_5400rpm{
    5400, 2, 34327, 1'300'000, 16'700'000, 1'800'000, 18'300'000, 1'500'000, 2'000'000,
    300'000, 100'000, 15'000, 760, 8, 15,
    {{{0, 792}, {624, 780}, {2048, 760}, {3728, 740}, {5344, 720}, {8096, 680}, {10976, 660},
      {12880, 630}, {15264, 600}, {18592, 540}, {23024, 480}, {27552, 440}, {29744, 420},
      {31344, 400}, {32512, 370}}}};
inline constexpr disk_profile disk_7200rpm{
    7200, 2, 27725, 900'000, 14'700'000, 1'400'000, 15'700'000, 1'200'000, 1'700'000,
    300'000, 100'000, 15'000, 3832, 16, 15,
    {{{0, 702}, {1376, 684}, {2832, 666}, {4240, 648}, {6976, 612}, {9760, 594}, {11552, 567},
      {13632, 540}, {16240, 504}, {18320, 486}, {19568, 459}, {21200, 432}, {23520, 396},
      {25216, 378}, {26320, 351}}}};

class disk_timing {
public:
    explicit disk_timing(std::uint64_t sectors = 0, disk_profile profile = disk_5400rpm) {
        configure(profile);
        reset(sectors);
    }

    void configure(const disk_profile &profile) noexcept { profile_ = profile; }
    [[nodiscard]] const disk_profile &profile() const noexcept { return profile_; }
    [[nodiscard]] std::uint64_t sectors() const noexcept { return total_sectors_; }
    [[nodiscard]] std::uint64_t revolution_ns() const noexcept { return 60'000'000'000ull / profile_.rpm; }
    [[nodiscard]] std::uint64_t average_rotation_ns() const noexcept { return revolution_ns() / 2; }

    void reset(std::uint64_t sectors) noexcept {
        total_sectors_ = sectors;
        // Zones fill from the outer edge; the family's larger models have more heads.
        heads_ = std::max<std::uint32_t>(1, profile_.heads);
        while (heads_ < 64 && capacity(heads_) < sectors) ++heads_;
        std::uint64_t lba = 0;
        for (std::uint32_t z = 0; z < profile_.zone_count; ++z) {
            zone_first_lba_[z] = lba;
            lba += static_cast<std::uint64_t>(zone_end_cylinder(z) - profile_.zones[z].first_cylinder) * heads_ *
                   profile_.zones[z].sectors_per_track;
        }
        head_cylinder_ = 0;
        head_track_ = 0;
        mechanism_free_ns_ = 0;
        last_ns_ = 0;
        for (auto &segment : segments_) segment = {};
        streaming_ = false;
        writes_ = {};
        write_count_ = 0;
        pending_write_sectors_ = 0;
        write_open_ = false;
        command_hit_ = false;
        counters = {};
    }

    [[nodiscard]] std::uint64_t phase_delay_ns(std::uint64_t now_ns,
                                               std::uint64_t lba,
                                               std::uint32_t sector_index,
                                               std::uint32_t sectors_total,
                                               bool write,
                                               std::uint8_t transfer_mode,
                                               bool bus_on_ports = false) noexcept {
        if (!sectors_total || sector_index >= sectors_total || lba >= total_sectors_)
            return 0;
        now_ns = std::max(now_ns, last_ns_);
        last_ns_ = now_ns;
        const bool first = sector_index == 0;
        if (first) {
            ++counters.commands;
            ++(write ? counters.write_commands : counters.read_commands);
        }
        const std::uint64_t ready_ns =
            write ? accept_write(now_ns, lba, first, sector_index + 1 == sectors_total)
                  : read_sector(now_ns, lba, first);
        const std::uint64_t media_wait = ready_ns > now_ns ? ready_ns - now_ns : 0;
        const std::uint64_t bus = bus_on_ports ? 0 : sector_transfer_ns(transfer_mode);
        const std::uint64_t delay = media_wait + bus;
        counters.media_wait_ns += media_wait;
        counters.transfer_ns += bus;
        counters.total_scheduled_ns += delay;
        last_ns_ = std::max(last_ns_, ready_ns);
        return delay;
    }

    disk_timing_stats counters{};

    // One 512-byte sector's time on the ATA bus in a transfer mode, as SET FEATURES selects it.
    [[nodiscard]] static std::uint64_t sector_transfer_ns(std::uint8_t mode) noexcept {
        // ATA transfer-mode encodings: PIO 0..4 = 08..0C, multiword DMA 0..2 = 20..22,
        // UDMA 0..2 = 40..42.
        constexpr std::array<std::uint64_t, 5> pio_bps = {
            3'333'333, 5'220'000, 8'333'333, 11'111'111, 16'666'667};
        constexpr std::array<std::uint64_t, 3> mdma_bps = {
            4'166'667, 13'333'333, 16'666'667};
        constexpr std::array<std::uint64_t, 3> udma_bps = {
            16'666'667, 25'000'000, 33'333'333};
        std::uint64_t bps = pio_bps[0];
        if (mode >= 0x08 && mode <= 0x0c) bps = pio_bps[mode - 0x08];
        else if (mode >= 0x20 && mode <= 0x22) bps = mdma_bps[mode - 0x20];
        else if (mode >= 0x40 && mode <= 0x42) bps = udma_bps[mode - 0x40];
        return (512'000'000'000ull + bps - 1) / bps;
    }

    // Settled seek between cylinders `distance` apart: through the track-to-track time at one
    // and the full-stroke time across the whole stroke, growing with the distance's square root,
    // which reproduces the specified average seek.
    [[nodiscard]] std::uint64_t seek_ns(std::uint64_t distance, bool write) const noexcept {
        if (!distance) return 0;
        const std::uint64_t track = write ? profile_.write_track_seek_ns : profile_.read_track_seek_ns;
        const std::uint64_t full = write ? profile_.write_full_stroke_ns : profile_.read_full_stroke_ns;
        // Distance 1 is the track-to-track seek, cylinders - 1 the full stroke.
        const std::uint64_t span = std::max<std::uint64_t>(1, profile_.cylinders - 2);
        const std::uint64_t fraction = isqrt(((distance - 1) << 32) / span);
        return track + (full - track) * std::min<std::uint64_t>(fraction, 1u << 16) / (1u << 16);
    }

    struct place {
        std::uint32_t zone, cylinder, head, sector, sectors_per_track;
        std::uint64_t track;
    };
    [[nodiscard]] place locate(std::uint64_t lba) const noexcept {
        std::uint32_t z = 0;
        while (z + 1 < profile_.zone_count && lba >= zone_first_lba_[z + 1]) ++z;
        const std::uint32_t spt = profile_.zones[z].sectors_per_track;
        const std::uint64_t offset = lba - zone_first_lba_[z];
        const std::uint64_t track_in_zone = offset / spt;
        const std::uint32_t cylinder =
            profile_.zones[z].first_cylinder + static_cast<std::uint32_t>(track_in_zone / heads_);
        const std::uint32_t head = static_cast<std::uint32_t>(track_in_zone % heads_);
        return {z, cylinder, head, static_cast<std::uint32_t>(offset % spt), spt,
                static_cast<std::uint64_t>(cylinder) * heads_ + head};
    }

    // A sector starts at its slot plus the track's skew: each head switch and each cylinder switch
    // shifts the format by the sectors that switch takes, so reading on across a track boundary
    // costs the switch and no lost revolution.
    [[nodiscard]] std::uint64_t sector_done_ns(const place &p, std::uint64_t at) const noexcept {
        const std::uint64_t revolution = revolution_ns();
        const std::uint64_t sector = revolution / p.sectors_per_track;
        const std::uint64_t head_skew = (profile_.head_switch_ns + sector - 1) / sector;
        const std::uint64_t cylinder_skew = (profile_.cylinder_switch_ns + sector - 1) / sector;
        const std::uint64_t cylinder_in_zone = p.cylinder - profile_.zones[p.zone].first_cylinder;
        const std::uint64_t skew =
            cylinder_in_zone * ((heads_ - 1) * head_skew + cylinder_skew) + p.head * head_skew;
        const std::uint64_t slot = (p.sector + skew) % p.sectors_per_track;
        const std::uint64_t start = slot * revolution / p.sectors_per_track;
        const std::uint64_t angle = at % revolution;
        const std::uint64_t wait = (start + revolution - angle) % revolution;
        return at + wait + sector;
    }

private:
    struct segment {
        bool valid{};
        std::uint64_t first{}, end{};
        std::uint64_t host_next{};
        std::uint64_t last_used{};
    };
    struct write_extent {
        std::uint64_t first{}, count{}, ready_ns{};
    };
    static constexpr std::uint32_t max_segments = 16;
    static constexpr std::uint32_t max_write_extents = 64;

    static std::uint64_t isqrt(std::uint64_t v) noexcept {
        std::uint64_t r = 0, bit = std::uint64_t{1} << 62;
        while (bit > v) bit >>= 2;
        while (bit) {
            if (v >= r + bit) { v -= r + bit; r = (r >> 1) + bit; }
            else r >>= 1;
            bit >>= 2;
        }
        return r;
    }

    [[nodiscard]] std::uint32_t zone_end_cylinder(std::uint32_t z) const noexcept {
        return z + 1 < profile_.zone_count ? profile_.zones[z + 1].first_cylinder : profile_.cylinders;
    }

    [[nodiscard]] std::uint64_t capacity(std::uint32_t heads) const noexcept {
        std::uint64_t sectors = 0;
        for (std::uint32_t z = 0; z < profile_.zone_count; ++z)
            sectors += static_cast<std::uint64_t>(zone_end_cylinder(z) - profile_.zones[z].first_cylinder) * heads *
                       profile_.zones[z].sectors_per_track;
        return sectors;
    }

    [[nodiscard]] std::uint32_t segment_sectors() const noexcept {
        return std::max<std::uint32_t>(1, profile_.buffer_sectors / std::max<std::uint32_t>(1, segment_count()));
    }

    [[nodiscard]] std::uint32_t segment_count() const noexcept {
        return std::clamp<std::uint32_t>(profile_.segments, 1, max_segments);
    }

    [[nodiscard]] std::uint64_t write_capacity() const noexcept {
        return std::max<std::uint64_t>(1, profile_.buffer_sectors / 2);
    }

    [[nodiscard]] std::uint64_t seek_to(const place &p, bool write) const noexcept {
        const std::uint64_t seek = seek_ns(p.cylinder > head_cylinder_ ? p.cylinder - head_cylinder_
                                                                      : head_cylinder_ - p.cylinder, write);
        return seek ? seek : p.track != head_track_ ? profile_.head_switch_ns : 0;
    }

    [[nodiscard]] std::uint64_t switch_to(const place &p) const noexcept {
        return p.track == head_track_      ? 0
             : p.cylinder != head_cylinder_ ? profile_.cylinder_switch_ns : profile_.head_switch_ns;
    }

    void book(const place &p, std::uint64_t seek, std::uint64_t settled, std::uint64_t done,
              bool write) noexcept {
        const std::uint64_t sector = revolution_ns() / p.sectors_per_track;
        counters.seek_ns += seek;
        counters.rotation_ns += done - settled - sector;
        counters.media_ns += sector;
        if (write) counters.drain_ns += done - (settled - seek);
        head_cylinder_ = p.cylinder;
        head_track_ = p.track;
    }

    std::uint64_t access(const place &p, std::uint64_t at, bool write) noexcept {
        const std::uint64_t seek = seek_to(p, write);
        const std::uint64_t done = sector_done_ns(p, at + seek);
        book(p, seek, at + seek, done, write);
        return done;
    }

    std::uint64_t next_sequential(const place &p, std::uint64_t at, bool write) noexcept {
        const std::uint64_t settled = at + switch_to(p);
        const std::uint64_t done = sector_done_ns(p, settled);
        book(p, settled - at, settled, done, write);
        return done;
    }

    void drain(std::uint64_t until) noexcept {
        while (write_count_ && !(write_open_ && write_count_ == 1)) {
            write_extent &e = writes_[0];
            const std::uint64_t start = std::max(mechanism_free_ns_, e.ready_ns);
            if (start >= until) return;
            stop_stream(start);
            std::uint64_t done = access(locate(e.first), start, true);
            for (std::uint64_t n = 1; n < e.count; ++n)
                done = next_sequential(locate(e.first + n), done, true);
            mechanism_free_ns_ = done;
            pending_write_sectors_ -= e.count;
            std::uint32_t victim = lru_segment();
            const std::uint64_t end = e.first + e.count;
            segments_[victim] = {true, end - std::min<std::uint64_t>(e.count, segment_sectors()), end,
                                 end, ++clock_};
            if (streaming_ && stream_segment_ == victim) streaming_ = false;
            std::move(writes_.begin() + 1, writes_.begin() + write_count_, writes_.begin());
            --write_count_;
        }
    }

    void stream_to(std::uint64_t until) noexcept {
        if (!streaming_) return;
        segment &s = segments_[stream_segment_];
        while (s.end < total_sectors_ && s.end < s.host_next + segment_sectors()) {
            const place p = locate(s.end);
            const std::uint64_t settled = stream_done_ns_ + switch_to(p);
            const std::uint64_t done = sector_done_ns(p, settled);
            if (done > until) return;
            book(p, settled - stream_done_ns_, settled, done, false);
            stream_done_ns_ = done;
            if (++s.end - s.first > segment_sectors()) s.first = s.end - segment_sectors();
        }
    }

    void stop_stream(std::uint64_t at) noexcept {
        if (!streaming_) return;
        stream_to(at);
        streaming_ = false;
    }

    void background(std::uint64_t now) noexcept {
        drain(now);
        if (!write_count_) stream_to(now);
    }

    [[nodiscard]] std::uint32_t lru_segment() const noexcept {
        std::uint32_t victim = 0;
        for (std::uint32_t n = 0; n < segment_count(); ++n) {
            if (!segments_[n].valid) return n;
            if (segments_[n].last_used < segments_[victim].last_used) victim = n;
        }
        return victim;
    }

    [[nodiscard]] segment *cached(std::uint64_t lba) noexcept {
        for (std::uint32_t n = 0; n < segment_count(); ++n)
            if (segments_[n].valid && lba >= segments_[n].first && lba < segments_[n].end)
                return &segments_[n];
        return nullptr;
    }

    [[nodiscard]] bool pending_write(std::uint64_t lba) const noexcept {
        for (std::uint32_t n = 0; n < write_count_; ++n)
            if (lba >= writes_[n].first && lba < writes_[n].first + writes_[n].count) return true;
        return false;
    }

    std::uint64_t read_sector(std::uint64_t now, std::uint64_t lba, bool first) noexcept {
        ++counters.read_sectors;
        background(now);
        segment *hit = cached(lba);
        const bool buffered = hit || pending_write(lba);
        const bool ahead = !buffered && streaming_ && lba >= segments_[stream_segment_].end &&
                           lba < segments_[stream_segment_].end + segment_sectors();
        if (first) {
            command_hit_ = buffered || ahead;
            if (command_hit_) ++counters.read_cache_hit_commands;
        }
        const std::uint64_t overhead = first ? (command_hit_ ? profile_.read_hit_overhead_ns
                                                             : profile_.read_miss_overhead_ns) : 0;
        counters.overhead_ns += overhead;
        const std::uint64_t at = now + overhead;
        if (buffered) {
            ++counters.read_cache_hit_sectors;
            if (hit) {
                hit->host_next = std::max(hit->host_next, lba + 1);
                hit->last_used = ++clock_;
            }
            return at;
        }
        if (ahead) {
            segment &s = segments_[stream_segment_];
            s.host_next = std::max(s.host_next, lba + 1);
            s.last_used = ++clock_;
            while (s.end <= lba) {
                stream_done_ns_ = next_sequential(locate(s.end), stream_done_ns_, false);
                if (++s.end - s.first > segment_sectors()) s.first = s.end - segment_sectors();
            }
            return std::max(at, stream_done_ns_);
        }
        stop_stream(at);
        const std::uint64_t done = access(locate(lba), std::max(at, mechanism_free_ns_), false);
        const std::uint32_t victim = lru_segment();
        segments_[victim] = {true, lba, lba + 1, lba + 1, ++clock_};
        stream_segment_ = victim;
        streaming_ = true;
        stream_done_ns_ = done;
        return done;
    }

    std::uint64_t accept_write(std::uint64_t now, std::uint64_t lba, bool first, bool last) noexcept {
        ++counters.write_sectors;
        const std::uint64_t overhead = first ? profile_.write_overhead_ns : 0;
        counters.overhead_ns += overhead;
        std::uint64_t at = now + overhead;
        if (first) write_open_ = false;
        background(at);
        stop_stream(at);
        while (pending_write_sectors_ >= write_capacity() || write_count_ == max_write_extents) {
            write_open_ = false;
            drain(std::max(mechanism_free_ns_, writes_[0].ready_ns) + 1);
            at = std::max(at, mechanism_free_ns_);
        }
        write_extent *open = write_count_ ? &writes_[write_count_ - 1] : nullptr;
        if (open && !first && open->first + open->count == lba) {
            open->count++;
            open->ready_ns = at;
        } else {
            writes_[write_count_++] = {lba, 1, at};
        }
        write_open_ = !last;
        pending_write_sectors_++;
        return at;
    }

    disk_profile profile_{disk_5400rpm};
    std::uint64_t total_sectors_{};
    std::uint32_t heads_{2};
    std::array<std::uint64_t, 15> zone_first_lba_{};
    std::uint32_t head_cylinder_{};
    std::uint64_t head_track_{};
    std::uint64_t mechanism_free_ns_{};
    std::uint64_t last_ns_{};
    std::array<segment, max_segments> segments_{};
    std::uint64_t clock_{};
    bool streaming_{};
    std::uint32_t stream_segment_{};
    std::uint64_t stream_done_ns_{};
    std::array<write_extent, max_write_extents> writes_{};
    std::uint32_t write_count_{};
    std::uint64_t pending_write_sectors_{};
    bool write_open_{};
    bool command_hit_{};
};

} // namespace ATA
