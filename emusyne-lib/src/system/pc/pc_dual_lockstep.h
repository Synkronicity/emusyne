#pragma once

#include <cstdint>
#include <deque>
#include <memory>
#include <vector>

namespace PC {

struct dual_lockstep {
    enum class rec_kind : uint8_t { port_read, irq_accept, device_write };

    struct record {
        rec_kind kind{};
        uint8_t size{};
        uint16_t port{};
        uint32_t address{};
        uint32_t value{};
        uint64_t cycle{};
    };

    bool enabled{};
    bool diverged{};
    uint64_t records_consumed{};
    uint64_t divergences{};
    uint64_t last_ram_hash_cycle{};
    std::deque<record> fifo;

    std::vector<uint8_t> follower_ram;

    void record_port_read(uint16_t port, uint8_t size, uint32_t value, uint64_t cycle) {
        fifo.push_back({rec_kind::port_read, size, port, 0, value, cycle});
    }

    void record_irq_accept(uint8_t vector, uint32_t eip, uint64_t cycle) {
        fifo.push_back({rec_kind::irq_accept, vector, 0, eip, 0, cycle});
    }

    void record_device_write(uint32_t address, uint8_t size, uint32_t value, uint64_t cycle) {
        fifo.push_back({rec_kind::device_write, size, 0, address, value, cycle});
    }
};

} // namespace PC
