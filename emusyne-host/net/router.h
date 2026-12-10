#pragma once

#include <memory>
#include "component/net/link.h"
#include "helpers/int.h"

namespace NET {

struct router {
    static constexpr u32 network = 0x0a005900; // 10.0.89.0/24
    static constexpr u32 router_address = network | 1, host_address = network | 2, guest_address = network | 100;
    static constexpr u8 router_mac[6] = {0x02, 0x45, 0x4d, 0x55, 0x00, 0x01};

    struct statistics {
        u64 frames_from_guest, frames_to_guest, frames_dropped;
        u64 udp_datagrams_out, udp_datagrams_in, tcp_connections, dns_queries;
    };

    explicit router(link &cable);
    ~router();
    router(const router &) = delete;
    router &operator=(const router &) = delete;

    bool start();
    [[nodiscard]] statistics stats() const;
    // When the guest was last handed data from outside the router, on std::chrono::steady_clock in
    // nanoseconds (0: never): a UDP datagram other than a DNS answer, or TCP data. The router's own
    // answers (DHCP, ARP, DNS asked of it) are not from outside.
    [[nodiscard]] i64 last_outside_ns() const;

private:
    struct impl;
    std::unique_ptr<impl> state;
};

} // namespace NET
