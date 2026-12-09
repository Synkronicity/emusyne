#pragma once

#include <cstdio>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "helpers/int.h"

struct device_report_link;

// Real Steel Battalion controllers (Capcom, 0A7B:D000) on the host's USB through an Xbox-to-USB adapter, each
// feeding an emulated controller's report link: their 26-byte input reports (interrupt endpoint 82h) in, the
// game's 22-byte lamp reports out (interrupt endpoint 01h). libusb-1.0 on a thread of its own; built without
// libusb (EMUSYNE_LIBUSB off), nothing is searched for and the status says so. Nothing here blocks its caller.
namespace host_usb {
inline constexpr u16 steel_battalion_vendor = 0x0a7b, steel_battalion_product = 0xd000;

struct steel_battalion_device {
    enum class state : u8 { claimed, failed };
    state now{};
    std::string where;  // "bus 1, port 2.1"
    std::string detail; // the last error, in libusb's words, with what to do
    const device_report_link *feeds{}; // the emulated controller it feeds, if any
    u32 reports_per_second{};
    u64 reports{}, lamp_reports{}, errors{};
    std::vector<u8> last_report; // the latest input report as it came
};

struct steel_battalion_status {
    bool built{};     // libusb compiled in
    bool searching{}; // an emulated controller wants a real one
    std::string error; // libusb itself would not start
    std::vector<steel_battalion_device> devices; // in the order found
};

// The emulated controllers that take a real one, in port order: the real ones go to them in the order they
// were found. Called every frame (cheap when nothing changed); empty stops the search and lets go of the real
// controllers, their lamps dark.
void steel_battalion_route(const std::vector<std::shared_ptr<device_report_link>> &links);
// Each input and lamp report that differs from the one before, into the log (off by default).
void steel_battalion_raw_log(bool on);
steel_battalion_status steel_battalion_status_now();

// Empty when the report looks like the controller's own (26 bytes, 00h then its length 1Ah), else what differs.
inline std::string check_steel_battalion_report(std::span<const u8> report) {
    std::string out;
    char line[64];
    if (report.size() != 26) {
        std::snprintf(line, sizeof line, "%zu bytes (26 expected)", report.size());
        out += line;
    }
    if (!report.empty() && report[0] != 0) {
        std::snprintf(line, sizeof line, "%sbyte 0 is %02Xh (00h expected)", out.empty() ? "" : ", ", report[0]);
        out += line;
    }
    if (report.size() > 1 && report[1] != report.size()) {
        std::snprintf(line, sizeof line, "%sbyte 1 is %02Xh (its length, %02zXh, expected)", out.empty() ? "" : ", ",
                      report[1], report.size());
        out += line;
    }
    return out;
}

// Bytes as two hex digits each, a space between.
inline std::string hex_bytes(std::span<const u8> bytes) {
    std::string out;
    out.reserve(bytes.size() * 3);
    char digits[4];
    for (size_t n = 0; n < bytes.size(); ++n) {
        std::snprintf(digits, sizeof digits, n ? " %02x" : "%02x", bytes[n]);
        out += digits;
    }
    return out;
}
}
