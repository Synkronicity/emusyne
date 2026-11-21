#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace ATA {

// A DVD-ROM drive spinning at a constant angular velocity, as a console's is: the data rate grows
// with the radius, 5x DVD (6.93 MB/s) at the outer edge (58 mm) and in proportion inward (2.9 MB/s
// at 24 mm); blocks fill the disc's area evenly from the inside out. A read that does not continue
// the last one waits half a revolution on average (about 2,900 rpm: 10.3 ms).
class optical_timing {
public:
    void reset(std::uint64_t blocks) noexcept {
        total_blocks_ = std::max<std::uint64_t>(1, blocks);
        next_block_ = ~std::uint64_t{0};
        free_ns_ = 0;
    }

    [[nodiscard]] std::uint64_t blocks() const noexcept { return total_blocks_; }

    // The drive takes one command at a time: a read starts when the last has finished.
    [[nodiscard]] std::uint64_t read_ns(std::uint64_t now_ns, std::uint64_t block, std::uint64_t count) noexcept {
        f64 t = static_cast<f64>(std::max(now_ns, free_ns_)) + command_ns;
        if (block != next_block_) {
            const f64 distance = next_block_ == ~std::uint64_t{0}
                ? 0.5 : static_cast<f64>(block > next_block_ ? block - next_block_ : next_block_ - block) / static_cast<f64>(total_blocks_);
            t += track_seek_ns + std::sqrt(std::min(distance, 1.0)) * (full_stroke_ns - track_seek_ns) + half_revolution_ns;
        }
        const f64 area = static_cast<f64>(std::min(block, total_blocks_)) / static_cast<f64>(total_blocks_);
        const f64 radius = std::sqrt(inner_mm * inner_mm + area * (outer_mm * outer_mm - inner_mm * inner_mm));
        const f64 bytes_per_ns = outer_bytes_per_ns * radius / outer_mm;
        t += static_cast<f64>(count) * 2048.0 / bytes_per_ns;
        free_ns_ = static_cast<std::uint64_t>(t);
        next_block_ = block + count;
        return free_ns_ - now_ns;
    }

private:
    static constexpr f64 inner_mm = 24.0, outer_mm = 58.0;
    static constexpr f64 outer_bytes_per_ns = 5 * 1'385'000.0 / 1e9; // 5x DVD
    static constexpr f64 command_ns = 250'000, track_seek_ns = 20'000'000, full_stroke_ns = 140'000'000;
    static constexpr f64 half_revolution_ns = 10'300'000;
    std::uint64_t total_blocks_{1}, next_block_{~std::uint64_t{0}}, free_ns_{};
};
}
