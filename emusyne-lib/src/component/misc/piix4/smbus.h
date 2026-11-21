#pragma once

#include <array>
#include <cstdint>

namespace PIIX4 {

// SMBus SDR SDRAM SPD endpoints at 0x50..0x53. Register layout/status/control: Intel 82371AB
// datasheet, sections 7.3.1-7.3.8.
// https://0x04.net/~mwk/doc/intel/82371ab.pdf
class smbus {
public:
    void reset(std::uint64_t ram_bytes) noexcept;
    [[nodiscard]] std::uint8_t read(std::uint8_t offset, std::uint64_t now_ns) noexcept;
    void write(std::uint8_t offset, std::uint8_t value, std::uint64_t now_ns) noexcept;
    void advance(std::uint64_t now_ns) noexcept;

    [[nodiscard]] bool pending() const noexcept { return busy_; }
    [[nodiscard]] std::uint64_t deadline_ns() const noexcept { return busy_ ? deadline_ns_ : 0; }
    // Completion/error status is W1C and gated by the current INTEREN bit.
    // KILL asserts the selected interrupt independently of INTEREN.
    [[nodiscard]] bool irq_pending() const noexcept {
        return ((control_ & 0x01) && (status_ & 0x0e)) || (status_ & 0x10);
    }

    [[nodiscard]] bool spd_present(std::uint8_t slot) const noexcept {
        return slot < present_.size() && present_[slot];
    }

    [[nodiscard]] std::uint8_t spd_byte(std::uint8_t slot, std::uint8_t index) const noexcept {
        return spd_present(slot) ? spd_[slot][index] : 0xff;
    }

private:
    struct transaction {
        std::uint8_t protocol{};
        std::uint8_t address{}; // bit 0 = read, upper seven bits = SMBus target
        std::uint8_t command{};
        std::uint8_t data0{};
        std::uint8_t data1{};
    };

    void start(std::uint64_t now_ns) noexcept;
    void complete() noexcept;
    void kill() noexcept;

    std::array<std::array<std::uint8_t, 256>, 4> spd_{};
    std::array<bool, 4> present_{};
    std::array<std::uint8_t, 4> pointer_{};
    std::uint8_t status_{}; // bit 0 busy; bits 1..4 W1C
    std::uint8_t control_{}; // START bit 6 always reads zero
    std::uint8_t command_{};
    std::uint8_t address_{};
    std::uint8_t data0_{};
    std::uint8_t data1_{};
    transaction active_{};
    std::uint64_t deadline_ns_{};
    bool busy_{};
};

} // namespace PIIX4
