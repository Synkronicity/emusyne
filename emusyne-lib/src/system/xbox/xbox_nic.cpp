#include "xbox_bus.h"
#include <cstdio>

namespace XBOX {
namespace {
constexpr u32 insignia_dns = 0x2e6540af; // 46.101.64.175
}

NVNET::mac::memory core::nic_memory() { return {this, bus_master_read, bus_master_write}; }

// Without bus mastering the controller cannot reach its ring.
void core::nic_transmit() {
    if (!(net_pci.command & 4)) {
        net.kick = false;
        return;
    }
    net.transmit(nic_memory(), [&](const std::vector<u8> &frame) {
        (void)nic_link.to_host.push(frame.data(), frame.size());
    });
}

// A frame arriving while the receiver is off or cannot master the bus is lost.
void core::advance_nic() {
    auto &in = nic_link.to_guest;
    if (in.empty()) return;
    bool moved = false;
    u32 size;
    while (const u8 *frame = in.front(size)) {
        if (net.receiving() && (net_pci.command & 4)) {
            if (!net.receive(nic_memory(), frame, size)) break;
            moved = true;
        }
        in.pop();
    }
    if (moved) lpc.set_device_irq(irq_source::nic, net.irq());
}

// The PHY reports the change and the NIC interrupts as its driver asked.
void core::apply_network_request() {
    i32 request = network_request.exchange(-1, std::memory_order_acq_rel);
    if (request >= 0 && request <= 2) network_wanted = request;
    const bool held = network_held_by_patch || display_synced;
    if (held) request = 0;
    else if (request < 0 && network_wanted >= 0) request = network_wanted;
    if (request < 0 || request > 2 || request == network_mode) return;
    network_mode = static_cast<u8>(request);
    nic_link.dns_server.store(request == 2 ? insignia_dns : 0, std::memory_order_relaxed);
    nic_link.plugged.store(request != 0, std::memory_order_release);
    net.connect(request != 0);
    lpc.set_device_irq(irq_source::nic, net.irq());
    static constexpr const char *modes[]{"no cable", "cable in", "cable in, Insignia's DNS"};
    std::fprintf(stderr, "[xbox] network: %s%s (frame %llu)\n", modes[network_mode],
                 network_held_by_patch ? ", while a patched game runs, until the next power-on"
                 : display_synced ? ", while the console runs at the display's rate" : "",
                 static_cast<unsigned long long>(frames));
}
}
