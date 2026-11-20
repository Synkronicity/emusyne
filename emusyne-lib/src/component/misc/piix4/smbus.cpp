#include "smbus.h"
#include "spd.h"

#include <cstddef>

namespace PIIX4 {
namespace {
constexpr std::uint8_t busy_bit = 0x01;
constexpr std::uint8_t complete_bit = 0x02;
constexpr std::uint8_t device_error_bit = 0x04;
constexpr std::uint8_t failed_bit = 0x10;
constexpr std::uint8_t clearable_bits = 0x1e;
constexpr std::uint8_t start_bit = 0x40;
constexpr std::uint8_t kill_bit = 0x02;
constexpr std::uint64_t mib = 1024ull * 1024;

// A 100-kHz SMBus byte-data read transfers address/command/address/data with ACKs.
[[nodiscard]] constexpr std::uint64_t transaction_ns(std::uint8_t protocol) noexcept {
    switch (protocol) {
        case 0x00: return 100'000; // quick
        case 0x04: return 200'000; // send/receive byte
        case 0x08: return 350'000; // byte data
        case 0x0c: return 450'000; // word data
        default: return 350'000;
    }
}
}

void smbus::reset(std::uint64_t ram_bytes) noexcept {
    spd_ = {};
    present_ = {};
    pointer_ = {};
    status_ = control_ = command_ = address_ = data0_ = data1_ = 0;
    active_ = {};
    deadline_ns_ = 0;
    busy_ = false;

    // Four BX6 DIMM sockets accept 8/16/32/64/128-MiB SDR SDRAM modules.
    if (ram_bytes < 8 * mib || ram_bytes > 512 * mib || ram_bytes % (8 * mib))
        return;
    std::uint64_t remaining = ram_bytes / mib;
    for (std::size_t slot = 0; slot < present_.size() && remaining; ++slot) {
        const std::uint32_t module_mb = remaining >= 128 ? 128 :
                                        remaining >= 64 ? 64 :
                                        remaining >= 32                                                    ? 32 :
                                        remaining >= 16                                                    ? 16 : 8;
        spd_[slot] = make_sdr_spd(module_mb);
        present_[slot] = true;
        remaining -= module_mb;
    }
    if (remaining) { spd_ = {}; present_ = {}; }
}

std::uint8_t smbus::read(std::uint8_t offset, std::uint64_t now_ns) noexcept {
    advance(now_ns);
    switch (offset) {
        case 0x00: return status_;
        case 0x01: return 0; // unused PIIX4 slave interface
        case 0x02: return control_; // START self-clears
        case 0x03: return command_;
        case 0x04: return address_;
        case 0x05: return data0_;
        case 0x06: return data1_;
        default: return 0xff;
    }
}

void smbus::write(std::uint8_t offset, std::uint8_t value,
                  std::uint64_t now_ns) noexcept {
    advance(now_ns);
    if (offset == 0x00) { // W1C status, never clear HOST_BUSY through I/O
        status_ &= static_cast<std::uint8_t>(~(value & clearable_bits));
        return;
    }
    if (offset == 0x02) {
        control_ = value & 0x1f;
        if ((value & kill_bit) && busy_) { kill(); return; }
        if (value & start_bit) start(now_ns);
        return;
    }
    // Intel requires these fields to remain untouched while HOST_BUSY is set.
    if (busy_) return;
    switch (offset) {
        case 0x03: command_ = value; break;
        case 0x04: address_ = value; break;
        case 0x05: data0_ = value; break;
        case 0x06: data1_ = value; break;
        default: break;
    }
}

void smbus::start(std::uint64_t now_ns) noexcept {
    // START is ignored until prior completion/error status is acknowledged.
    if (busy_ || (status_ & clearable_bits) || (control_ & kill_bit)) return;
    active_ = {static_cast<std::uint8_t>(control_ & 0x1c), address_,
               command_, data0_, data1_};
    busy_ = true;
    status_ |= busy_bit;
    deadline_ns_ = now_ns + transaction_ns(active_.protocol);
}

void smbus::kill() noexcept {
    busy_ = false;
    deadline_ns_ = 0;
    status_ = static_cast<std::uint8_t>((status_ & ~busy_bit) | failed_bit);
}

void smbus::advance(std::uint64_t now_ns) noexcept {
    if (!busy_ || now_ns < deadline_ns_) return;
    busy_ = false;
    deadline_ns_ = 0;
    status_ &= static_cast<std::uint8_t>(~busy_bit);
    complete();
}

void smbus::complete() noexcept {
    const std::uint8_t target = active_.address >> 1;
    const std::uint8_t slot = static_cast<std::uint8_t>(target - 0x50);
    const bool found = target >= 0x50 && target <= 0x53 && spd_present(slot);
    const bool reading = (active_.address & 1) != 0;
    bool accepted = found;
    if (found) {
        switch (active_.protocol) {
            case 0x00: // quick device-presence probe
                break;
            case 0x04: // send-byte sets EEPROM pointer; receive-byte reads it
                if (reading) {
                    data0_ = spd_[slot][pointer_[slot]++];
                } else {
                    pointer_[slot] = active_.command;
                }
                break;
            case 0x08: // SMBus byte-data read (BIOS: control 0x48)
                if (!reading) { accepted = false; break; } // SPD write-protected
                data0_ = spd_[slot][active_.command];
                pointer_[slot] = static_cast<std::uint8_t>(active_.command + 1);
                break;
            case 0x0c: // sequential two-byte EEPROM read
                if (!reading) { accepted = false; break; }
                data0_ = spd_[slot][active_.command];
                data1_ = spd_[slot][static_cast<std::uint8_t>(active_.command + 1)];
                pointer_[slot] = static_cast<std::uint8_t>(active_.command + 2);
                break;
            default:
                accepted = false;
                break;
        }
    }
    status_ |= accepted ? complete_bit : device_error_bit;
}

} // namespace PIIX4
