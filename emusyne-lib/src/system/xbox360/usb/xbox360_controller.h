#pragma once
#include "component/usb/device.h"
#include "helpers/hardware_catalog.h"
#include "helpers/physical_io.h"
#include <array>
#include <vector>

namespace XBOX360 { struct core; }
namespace XBOX360::USB {
// The Xbox 360 wired controller (Microsoft 045Eh:028Eh), a full-speed USB device: the gamepad's
// 20-byte input report on interrupt endpoint 1 IN, its LED and rumble messages on endpoint 1 OUT.
// Its other interfaces (the headset port, the plug-in module port, the security method) are
// described as the controller describes them; what reaches them is reported (report_unmodelled).
struct gamepad final : ::USB::device {
    static constexpr u32 report_size = 20;
    std::vector<HID_digital_button *> buttons;
    std::vector<HID_analog_axis *> axes;
    // The last LED pattern (01 03 nn) and rumble strengths (00 08 00 ll rr) the console sent.
    u8 led{};
    std::array<u8, 2> rumble{};
    // String 3, the serial number (UTF-16LE, with its length and type bytes).
    std::vector<u8> serial;
    // The security method's identity, the first 11 bytes of its identification block.
    std::array<u8, 11> identity{};

    std::array<u8, report_size> controls() const;
    void bus_reset() override;
protected:
    u8 control_packet_size() const override { return 8; }
    std::span<const u8> descriptor(u8 type, u8 index) const override;
    bool request(const ::USB::setup_packet &setup, std::span<const u8> data, std::vector<u8> &reply) override;
    ::USB::handshake data_in(u8 endpoint, std::span<u8> data, u32 &count) override;
    ::USB::handshake data_out(u8 endpoint, std::span<const u8> data) override;
    bool configure(u8 value) override;
private:
    std::array<u8, report_size> last{};
    bool reported{};
    // Status messages the pad sends before its next input report.
    std::vector<std::vector<u8>> status;
};

// A controller as the hardware catalog sees it: the gamepad and its host controls.
struct controller {
    gamepad pad;
    physical_io_device hid{};
    explicit controller(u32 instance);
};

// One of the console's USB ports a controller plugs into: an OHCI controller's root port.
struct controller_port {
    XBOX360::core *board{};
    u8 ohci{}, root_port{};
    controller *plugged{};
};
attachment_port_binding bind_controller_port(void *console, catalog_id port_id);
// Each port's OHCI controller and root port.
void wire_controller_ports(XBOX360::core &board);
namespace DEVICE {
void *create_controller(void *context, device_instance_id instance_id);
void release_controller(void *context, void *device);
void power_on_controller(void *device);
void power_off_controller(void *device);
attachment_endpoint_binding bind_controller_endpoint(void *device);
void *bind_controller_hid(void *device);
}
}
