#include "component/misc/piix4/smbus.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>

namespace {
void require(bool ok, const char *why) {
    if (!ok) { std::fprintf(stderr, "piix4-smbus: %s\n", why); std::exit(1); }
}

std::uint8_t byte_data(PIIX4::smbus &bus, std::uint64_t now,
                       std::uint8_t address, std::uint8_t command) {
    bus.write(0, 0x1e, now); // W1C prior completion before next START
    bus.write(3, command, now);
    bus.write(4, address, now);
    bus.write(2, 0x48, now); // START | BYTE_DATA, interrupt disabled
    require(bus.pending() && (bus.read(0, now) & 1), "START must set HOST_BUSY");
    const auto deadline = bus.deadline_ns();
    require(deadline > now, "completion needs a future guest deadline");
    bus.advance(deadline - 1);
    require(bus.pending(), "transaction completed before deadline");
    bus.advance(deadline);
    require(!bus.pending() && !(bus.read(0, deadline) & 1), "BUSY must clear at deadline");
    require(!bus.irq_pending(), "polling BIOS transaction must not request IRQ");
    return bus.read(5, deadline);
}

unsigned checksum(PIIX4::smbus &bus, std::uint8_t slot) {
    unsigned sum = 0;
    for (unsigned i = 0; i < 63; ++i)
        sum += bus.spd_byte(slot, static_cast<std::uint8_t>(i));
    return sum & 0xff;
}

std::uint64_t capacity_bytes(PIIX4::smbus &bus, std::uint8_t slot) {
    const unsigned row = bus.spd_byte(slot, 3), col = bus.spd_byte(slot, 4);
    const unsigned ranks = bus.spd_byte(slot, 5);
    const unsigned width = bus.spd_byte(slot, 6) |
                           (static_cast<unsigned>(bus.spd_byte(slot, 7)) << 8);
    const unsigned chips = width / bus.spd_byte(slot, 13);
    return (1ull << (row + col)) * bus.spd_byte(slot, 17) *
           bus.spd_byte(slot, 13) * chips * ranks / 8;
}
}

int main() {
    constexpr std::uint64_t mib = 1024ull * 1024;
    PIIX4::smbus bus;
    bus.reset(64 * mib);
    require(bus.spd_present(0) && !bus.spd_present(1), "64 MiB must use one DIMM");
    require(capacity_bytes(bus, 0) == 64 * mib, "64 MiB SPD geometry contradicts RAM");
    require(bus.spd_byte(0, 31) == 0x10 && bus.spd_byte(0, 63) == checksum(bus, 0),
            "64 MiB rank density/checksum invalid");
    require(byte_data(bus, 1000, 0xa1, 0) == 0x80, "SPD byte 0 read failed");
    require((bus.read(0, 500'000) & 0x02) != 0, "success must set INTER status");
    require(byte_data(bus, 600'000, 0xa1, 2) == 0x04, "SPD memory type must be SDRAM");
    require(byte_data(bus, 1'100'000, 0xa1, 5) == 1, "64 MiB SPD must be one rank");
    require(byte_data(bus, 1'600'000, 0xa1, 31) == 0x10,
            "one-rank density must be 64 MiB");

    bus.write(0, 0x1e, 2'000'000);
    bus.write(3, 2, 2'000'000);
    bus.write(4, 0xa3, 2'000'000); // absent 0x51
    bus.write(2, 0x48, 2'000'000);
    bus.advance(bus.deadline_ns());
    require((bus.read(0, 2'400'000) & 0x04) != 0,
            "absent SPD endpoint must set DEV_ERR, not return false data");
    bus.write(0, 0x04, 2'400'000);
    require((bus.read(0, 2'400'000) & 0x04) == 0, "DEV_ERR must be W1C");

    bus.write(3, 31, 3'000'000);
    bus.write(4, 0xa1, 3'000'000);
    bus.write(2, 0x49, 3'000'000); // IRQ-enabled byte-data read
    require(bus.read(2, 3'000'000) == 0x09, "START must self-clear on control read");
    bus.write(3, 2, 3'000'000); // forbidden during HOST_BUSY; must not alter latched command
    bus.advance(bus.deadline_ns());
    require(bus.read(5, 3'400'000) == 0x10 && bus.irq_pending(),
            "completion must use latched command and assert enabled IRQ");
    bus.write(2, 0x08, 3'400'000); // clear live INTEREN after completion
    require(!bus.irq_pending() && (bus.read(0, 3'400'000) & 0x02),
            "disabling INTEREN must mask retained completion status");
    bus.write(2, 0x09, 3'400'000);
    require(bus.irq_pending(), "live INTEREN must unmask retained completion status");
    bus.write(0, 0x02, 3'400'000);
    require(!bus.irq_pending() && bus.read(0, 3'400'000) == 0,
            "W1C completion must deassert IRQ and allow next START");

    bus.write(3, 0, 4'000'000);
    bus.write(4, 0xa1, 4'000'000);
    bus.write(2, 0x49, 4'000'000);
    bus.write(2, 0x0a, 4'000'000); // KILL asserts interrupt even without INTEREN
    require(!bus.pending() && (bus.read(0, 4'000'000) & 0x10) && bus.irq_pending(),
            "KILL must abort and latch FAILED");
    bus.write(0, 0x10, 4'000'000);
    require(bus.read(0, 4'000'000) == 0 && !bus.irq_pending(),
            "FAILED must be W1C");

    bus.reset(128 * mib);
    require(bus.spd_present(0) && !bus.spd_present(1), "128 MiB must use one DIMM");
    require(capacity_bytes(bus, 0) == 128 * mib && bus.spd_byte(0, 5) == 2,
            "128 MiB SPD must be two 64 MiB ranks");
    require(bus.spd_byte(0, 31) == 0x10 && bus.spd_byte(0, 63) == checksum(bus, 0),
            "128 MiB density/checksum invalid");
    require(byte_data(bus, 5'000'000, 0xa1, 5) == 2,
            "BIOS-style byte read must see two ranks");
    bus.reset(256 * mib);
    require(bus.spd_present(0) && bus.spd_present(1) && !bus.spd_present(2),
            "256 MiB must expose two 128 MiB DIMMs at A0/A2");
    require(capacity_bytes(bus, 0) + capacity_bytes(bus, 1) == 256 * mib,
            "multiple SPD capacities must sum to configured RAM");
    for (const std::uint32_t mb : {8u, 16u, 32u}) {
        bus.reset(mb * mib);
        require(bus.spd_present(0) && !bus.spd_present(1),
                "small BX6 RAM must use one DIMM");
        require(capacity_bytes(bus, 0) == mb * mib &&
                    bus.spd_byte(0, 63) == checksum(bus, 0),
                "small DIMM geometry/checksum contradicts configured RAM");
        require(bus.spd_byte(0, 31) == (mb == 8 ? 0x02 : 0x04) &&
                    bus.spd_byte(0, 5) == (mb == 32 ? 2 : 1) &&
                    bus.spd_byte(0, 13) == (mb == 8 ? 16 : 8) &&
                    bus.spd_byte(0, 17) == 2,
                "small DIMM rank density/device organization invalid");
        require(byte_data(bus, 6'000'000, 0xa1, 31) ==
                    (mb == 8 ? 0x02 : 0x04),
                "BIOS byte-data read must expose small DIMM rank density");
    }
    bus.reset(96 * mib);
    require(bus.spd_present(0) && bus.spd_present(1) &&
                capacity_bytes(bus, 0) + capacity_bytes(bus, 1) == 96 * mib,
            "mixed 64+32 MiB DIMMs must describe configured RAM");
    bus.reset(12 * mib);
    require(!bus.spd_present(0), "unrepresentable RAM must not get fictitious SPD");
    std::puts("piix4-smbus: pass");
}
