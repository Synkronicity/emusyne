#pragma once

#include <array>

#include "helpers/int.h"
#include "component/misc/piix4/smbus.h"
#include "component/misc/sst29ee010/sst29ee010.h"

namespace PC {

struct bx6_chipset {
    std::array<u8, 256> host{}; // 82443BX, bus 0 device 0
    std::array<u8, 256> agp{}; // 82443BX host-to-AGP bridge, bus 0 device 1
    std::array<u8, 256> isa{}; // 82371EB PIIX4E, device 7 function 0
    std::array<u8, 256> usb{}; // PIIX4E function 2
    std::array<u8, 256> pm{}; // PIIX4E function 3 power/SMBus config
    PIIX4::smbus smbus{};
    SST29EE010::core flash{}; // the BIOS part
    bool smbus_irq_level{};
    u16 pm_status{};
    u16 pm_enable{};
    u16 pm_control{};
    u16 pm_global_enable{};
    u32 pm_gpio_output{0x7fff'bfffu};
    u64 pm_timer_last_half{};

    void reset(u32 ram_bytes);
};

} // namespace PC
