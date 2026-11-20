
#pragma once
#include <cstdio>
#include "component/controller/sega_de9.h"
#include "helpers/hardware_catalog.h"
#include "genesis.h"

namespace genesis {
struct controller_port {
    u32 index{};
    sega_de9_host_context host{};
    void *controller_ptr{};
    const sega_de9_device_operations *controller_operations{};
    u16 data_lines{};
    u8 control{};

    void connect(void *ptr, const sega_de9_device_operations *operations);
    u16 read_data();
    void write_data(u16 val);
    u16 read_control() const;
    void write_control(u16 val);

    // Serial mode: S-CTRL bits 5:4 == 11; TxData/RxData/S-Ctrl registers.
    // bit0 TX-busy, bit1 RX-ready.
    u8 s_ctrl{};
    bool serial_mode() const { return (s_ctrl & 0x30) == 0x30; }
    u16 read_s_ctrl() const { return s_ctrl & ~0x03u; }
    void write_s_ctrl(u16 val) { s_ctrl = val & 0xFF; }
    void write_tx_data(u16 val) const { if (serial_mode()) { putchar(val & 0xFF); fflush(stdout); } }
    u16 read_rx_data() const { return 0; }

private:
    void refresh();
};

attachment_port_binding bind_controller_port(void *device, catalog_id port_id);

}
