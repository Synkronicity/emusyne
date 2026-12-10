#pragma once
#include "component/usb/device.h"
#include "helpers/device_report_link.h"
#include "helpers/hardware_catalog.h"
#include "helpers/physical_io.h"
#include "xbox_memory_unit.h"
#include <array>

namespace XBOX::USB {
// Capcom's Steel Battalion controller, 0A7B:D000: an XID device of its own type (80h, subtype 01h), on a controller
// port with no hub of its own. Its 26-byte input report on interrupt endpoint 2 IN: 39 buttons and switches, the
// aiming lever (holds where it is put), the rotation lever and the sight-change stick (spring-centered), three
// pedals, the tuner dial (16 detents, turning endlessly) and the gear lever (R, N, 1-5). Its 22-byte output
// report on endpoint 1 OUT lights 38 lamps, a 4-bit brightness each.
struct steel_battalion final : ::USB::device {
    static constexpr u32 report_size = 26;
    // Its controls in HID order: the 34 momentary buttons in report-bit order, the 5 toggle switches (a press
    // flips one), then the tuner's and gear lever's step buttons.
    static constexpr u32 momentary_buttons = 34, toggles = 5;
    enum steps : u32 { tuner_left = momentary_buttons + toggles, tuner_right, gear_down, gear_up, button_count };
    // Axes in HID order: aiming X and Y, rotation, sight change X and Y, the left, middle and right pedals, then the
    // tuner (0-15) and the gear lever (0 R, 1 N, 2-6 first to fifth), which a panel can set outright.
    enum axes : u32 { aim_x, aim_y, rotation, sight_x, sight_y, pedal_left, pedal_middle, pedal_right, tuner_axis,
                      gear_axis, axis_count };
    // indicators: 0-41 the lamps by output nibble (4-33 the lit buttons, 35-41 the gear lamps R, N, 1-5), 48-52 the
    // toggle switches (1 on), 56 the tuner, 57 the gear lever as gear_axis counts it.
    static constexpr u32 toggle_indicator = 48, tuner_indicator = 56, gear_indicator = 57, indicator_count = 64;
    // A real controller on the host: hid.controller.report_link, this link. While the frontend feeds it, its
    // reports are the game's, with the momentary buttons of the bound controls and the panel added, and the game's
    // lamp reports go out to it.
    static constexpr u32 lamp_report_size = 22;
    physical_io_device hid{};
    std::shared_ptr<device_report_link> link{std::make_shared<device_report_link>()};

    explicit steel_battalion(u32 instance);
    // Once a frame: the toggles, tuner and gear lever take the presses and panel settings since the last.
    void frame();
    std::array<u8, report_size> report() const { return latched_valid ? latched : controls(); }
    void latch() { latched = controls(); latched_valid = true; }
    void unlatch() { latched_valid = false; }
    void bus_reset() override;
    // A report's control, as the device reports it: a button or switch (HID order) pressed or on, and an axis in
    // the axis's own units (as analog_axes counts them). The gear lever between gears reads as gear_between.
    static constexpr u32 gear_between = ~0u;
    static bool report_button(std::span<const u8> report, u32 button);
    static u32 report_axis(std::span<const u8> report, u32 axis);
protected:
    u8 control_packet_size() const override { return 8; }
    std::span<const u8> descriptor(u8 type, u8 index) const override;
    bool request(const ::USB::setup_packet &setup, std::span<const u8> data, std::vector<u8> &reply) override;
    ::USB::handshake data_in(u8 endpoint, std::span<u8> data, u32 &count) override;
    ::USB::handshake data_out(u8 endpoint, std::span<const u8> data) override;
    bool configure(u8 value) override;
private:
    std::array<u8, report_size> controls() const;
    void set_lamps(std::span<const u8> data);
    std::array<u8, report_size> latched{}, last{};
    bool latched_valid{}, reported{};
    std::array<bool, toggles> switched{};
    std::array<u32, button_count> held{};
    u8 tuner{};
    u8 gear{1}; // N
    std::array<u32, 2> panel_seen{~0u, ~0u}; // the tuner's and gear lever's panel settings, as last taken
    std::array<u32, 2> host_seen{0, 1}; // the tuner's and gear lever's host input, as last taken: at rest
};
inline constexpr endpoint_operations steel_battalion_operations{};
namespace DEVICE {
void *create_steel_battalion(void *context, device_instance_id instance_id);
void release_steel_battalion(void *context, void *device);
void power_on_steel_battalion(void *device);
void power_off_steel_battalion(void *device);
attachment_endpoint_binding bind_steel_battalion_endpoint(void *device);
void *bind_steel_battalion_hid(void *device);
}
}
