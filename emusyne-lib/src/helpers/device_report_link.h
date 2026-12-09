#pragma once

#include <algorithm>
#include <array>
#include <mutex>
#include <span>

#include "helpers/int.h"

// A real device on the host that speaks an emulated device's own reports (a Steel Battalion controller on the
// host's USB): the frontend posts the real device's input reports and takes the output reports the machine sends
// the emulated device, to send on. Any thread: the frontend's USB thread, the GUI and the emulation each take the
// lock for a copy of a report at most.
struct device_report_link {
    static constexpr u32 capacity = 64;

    // The frontend: a real device feeds the link (false when it is gone or let go: the emulated device's own
    // controls take over again).
    void set_live(bool live) {
        std::lock_guard guard{lock};
        live_ = live;
        if (!live) input_size = 0;
    }
    bool live() const {
        std::lock_guard guard{lock};
        return live_;
    }
    // The frontend: the real device's latest input report.
    void post_input(std::span<const u8> report) {
        std::lock_guard guard{lock};
        input_size = static_cast<u32>(std::min<size_t>(report.size(), capacity));
        std::copy_n(report.begin(), input_size, input_bytes.begin());
        ++input_seq;
    }
    // The device: the latest input report while a real device feeds the link (its size, 0 when none).
    u32 input(std::span<u8> report, u64 *seq = nullptr) const {
        std::lock_guard guard{lock};
        if (!live_) return 0;
        const u32 size = static_cast<u32>(std::min<size_t>(report.size(), input_size));
        std::copy_n(input_bytes.begin(), size, report.begin());
        if (seq) *seq = input_seq;
        return size;
    }
    // The device: an output report the machine sent it, whether or not a real device takes it.
    void post_output(std::span<const u8> report) {
        std::lock_guard guard{lock};
        output_size = static_cast<u32>(std::min<size_t>(report.size(), capacity));
        std::copy_n(report.begin(), output_size, output_bytes.begin());
        ++output_seq;
    }
    // The frontend: the latest output report when it is newer than seen (seen then updated), else 0.
    u32 take_output(std::span<u8> report, u64 &seen) const {
        std::lock_guard guard{lock};
        if (!output_seq || output_seq == seen) return 0;
        seen = output_seq;
        const u32 size = static_cast<u32>(std::min<size_t>(report.size(), output_size));
        std::copy_n(output_bytes.begin(), size, report.begin());
        return size;
    }

private:
    mutable std::mutex lock;
    bool live_{};
    std::array<u8, capacity> input_bytes{}, output_bytes{};
    u32 input_size{}, output_size{};
    u64 input_seq{}, output_seq{};
};
