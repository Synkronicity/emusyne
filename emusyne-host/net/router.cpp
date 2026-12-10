#include "router.h"
#include "helpers/report_unmodelled.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>
#include <random>
#include <string>
#include <thread>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <mmsystem.h>
#ifndef SIO_UDP_CONNRESET
#define SIO_UDP_CONNRESET _WSAIOW(IOC_VENDOR, 12)
#endif
#else
#include <arpa/inet.h>
#include <cerrno>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace NET {
namespace {

#ifdef _WIN32
using socket_t = SOCKET;
constexpr socket_t no_socket = INVALID_SOCKET;
void close_socket(socket_t s) { closesocket(s); }
int last_error() { return WSAGetLastError(); }
bool would_block(int e) { return e == WSAEWOULDBLOCK; }
bool connecting(int e) { return e == WSAEWOULDBLOCK || e == WSAEINPROGRESS; }
bool set_nonblocking(socket_t s) { u_long on = 1; return ioctlsocket(s, FIONBIO, &on) == 0; }
int poll_sockets(pollfd *fds, size_t count, int timeout) { return WSAPoll(fds, ULONG(count), timeout); }
// A poll's timeout rounds up to the system timer's tick, 15.6 ms by default.
void fine_timer(bool on) { on ? timeBeginPeriod(1) : timeEndPeriod(1); }
constexpr int shut_write = SD_SEND;
constexpr int send_flags = 0;
#else
using socket_t = int;
constexpr socket_t no_socket = -1;
void close_socket(socket_t s) { ::close(s); }
int last_error() { return errno; }
bool would_block(int e) { return e == EWOULDBLOCK || e == EAGAIN; }
bool connecting(int e) { return e == EINPROGRESS || e == EWOULDBLOCK || e == EAGAIN; }

bool set_nonblocking(socket_t s) {
    const int flags = fcntl(s, F_GETFL, 0);
    return flags >= 0 && fcntl(s, F_SETFL, flags | O_NONBLOCK) == 0;
}

int poll_sockets(pollfd *fds, size_t count, int timeout) { return ::poll(fds, static_cast<nfds_t>(count), timeout); }
void fine_timer(bool) {}
constexpr int shut_write = SHUT_WR;
#ifdef MSG_NOSIGNAL
constexpr int send_flags = MSG_NOSIGNAL;
#else
constexpr int send_flags = 0;
#endif
#endif

// Windows reports an ICMP port-unreachable for a datagram as the UDP socket's next recvfrom
// failing, WSAECONNRESET, in place of a datagram that came.
void no_connection_reset(socket_t s) {
#ifdef _WIN32
    BOOL off = FALSE;
    DWORD bytes = 0;
    WSAIoctl(s, SIO_UDP_CONNRESET, &off, sizeof off, nullptr, 0, &bytes, nullptr, nullptr);
#else
#endif
}

// A peer that has gone leaves its socket writable but closed: writing must not raise SIGPIPE.
void no_sigpipe(socket_t s) {
#ifdef SO_NOSIGPIPE
    int on = 1;
    setsockopt(s, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof on);
#else
#endif
}

sockaddr_in socket_address(u32 address, u16 port) {
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(address);
    a.sin_port = htons(port);
    return a;
}

using clock_type = std::chrono::steady_clock;
using time_point = clock_type::time_point;
using std::chrono::milliseconds;

u16 get16(const u8 *p) { return static_cast<u16>(p[0] << 8 | p[1]); }
u32 get32(const u8 *p) { return static_cast<u32>(p[0]) << 24 | static_cast<u32>(p[1]) << 16 | static_cast<u32>(p[2]) << 8 | p[3]; }
void put16(u8 *p, u32 v) { p[0] = static_cast<u8>(v >> 8); p[1] = static_cast<u8>(v); }
void put32(u8 *p, u32 v) { p[0] = static_cast<u8>(v >> 24); p[1] = static_cast<u8>(v >> 16); p[2] = static_cast<u8>(v >> 8); p[3] = static_cast<u8>(v); }

u32 sum16(u32 sum, const u8 *p, size_t size) {
    for (; size > 1; p += 2, size -= 2) sum += get16(p);
    if (size) sum += static_cast<u32>(p[0]) << 8;
    return sum;
}

u16 fold(u32 sum) {
    while (sum >> 16) sum = (sum & 0xffff) + (sum >> 16);
    return static_cast<u16>(~sum);
}

// TCP's and UDP's checksum, over the IPv4 pseudo-header and the whole segment.
u16 transport_checksum(u8 protocol, u32 source, u32 destination, const u8 *segment, size_t size) {
    u8 pseudo[12];
    put32(pseudo, source);
    put32(pseudo + 4, destination);
    pseudo[8] = 0;
    pseudo[9] = protocol;
    put16(pseudo + 10, static_cast<u32>(size));
    return fold(sum16(sum16(0, pseudo, sizeof pseudo), segment, size));
}

// Sequence numbers wrap: a is before b when the distance from b back to a is under half the space.
bool before(u32 a, u32 b) { return static_cast<i32>(a - b) < 0; }

constexpr u8 proto_icmp = 1, proto_tcp = 6, proto_udp = 17;
constexpr u8 tcp_fin = 1, tcp_syn = 2, tcp_rst = 4, tcp_psh = 8, tcp_ack = 16;
constexpr size_t ethernet_header = 14, ipv4_header = 20, mtu = 1500;
constexpr u32 broadcast_all = 0xffffffff, broadcast_net = router::network | 0xff;
constexpr size_t tcp_buffer = 256 * 1024, guest_queue_limit = 8 * 1024 * 1024;
constexpr u16 tcp_mss = mtu - ipv4_header - 20;

} // namespace

struct router::impl {
    NET::link &cable;
    mutable std::mutex lock;
    std::deque<std::vector<u8>> to_guest;
    size_t to_guest_bytes{};
    statistics counters{};
    // When the guest was last handed data from outside (last_outside_ns), read without the lock.
    std::atomic<i64> outside_at{};
    u8 guest_mac[6]{};
    bool guest_known{};
    u32 guest_ip{guest_address};
    u16 ip_id{1};
    std::mt19937 rng{std::random_device{}()};

    bool started{}, sockets_ready{};
    std::atomic<bool> quit{};
    std::thread host_thread, resolver_thread;
    socket_t wake_socket{no_socket};
    sockaddr_in wake_address{};

    struct udp_binding {
        u16 guest_port;
        socket_t s;
        time_point last;
    };
    std::vector<udp_binding> udp;

    struct tcp_connection {
        u32 remote, guest;
        u16 remote_port, guest_port;
        socket_t s{no_socket};
        enum class phase { connecting, syn_received, open, closed } state{phase::connecting};
        u32 iss{}, snd_una{}, rcv_nxt{};
        u32 sent{};
        u32 guest_window{};
        u16 mss{536};
        std::vector<u8> outbound;
        std::vector<u8> inbound;
        bool host_eof{}, fin_sent{}, fin_acked{}, guest_fin{}, host_shut{};
        time_point retransmit_at{}, linger_until{};
        int rto{1000};
        [[nodiscard]] u32 snd_nxt() const { return snd_una + sent + (fin_sent ? 1 : 0); }
        [[nodiscard]] u16 window() const { return static_cast<u16>(std::min<size_t>(0xffff, tcp_buffer - outbound.size())); }
    };
    std::vector<std::unique_ptr<tcp_connection>> tcp;

    struct fragments {
        u32 source, destination;
        u16 id;
        u8 protocol;
        std::vector<u8> data;
        std::vector<std::pair<u32, u32>> pieces;
        u32 total{};
        time_point started;
    };
    std::vector<fragments> reassembly;

    struct dns_lookup {
        std::vector<u8> query;
        u16 guest_port{};
        u16 type{};
        std::string name;
        int rcode{};
        std::vector<u32> addresses;
    };
    std::mutex resolver_lock;
    std::condition_variable resolver_wake;
    std::deque<dns_lookup> lookups, answers;

    explicit impl(NET::link &l) : cable(l) {}

    void poke() {
        if (wake_socket == no_socket) return;
        const char byte = 0;
        sendto(wake_socket, &byte, 1, 0, reinterpret_cast<const sockaddr *>(&wake_address), sizeof wake_address);
    }

    void note_outside(time_point at) {
        outside_at.store(std::chrono::duration_cast<std::chrono::nanoseconds>(at.time_since_epoch()).count(),
                         std::memory_order_relaxed);
    }

    void queue(std::vector<u8> &&frame) {
        to_guest_bytes += frame.size();
        to_guest.push_back(std::move(frame));
        ++counters.frames_to_guest;
    }

    void emit_ipv4(u8 protocol, u32 source, u32 destination, const u8 *payload, size_t size, bool broadcast = false) {
        const u16 id = ip_id++;
        size_t offset = 0;
        do {
            size_t part = size - offset;
            const bool more = ipv4_header + part > mtu;
            if (more) part = (mtu - ipv4_header) & ~static_cast<size_t>(7);
            std::vector<u8> f(ethernet_header + ipv4_header + part);
            if (broadcast || !guest_known) std::memset(f.data(), 0xff, 6);
            else std::memcpy(f.data(), guest_mac, 6);
            std::memcpy(f.data() + 6, router_mac, 6);
            put16(f.data() + 12, 0x0800);
            u8 *ip = f.data() + ethernet_header;
            ip[0] = 0x45;
            put16(ip + 2, static_cast<u32>(ipv4_header + part));
            put16(ip + 4, id);
            put16(ip + 6, (more ? 0x2000 : 0) | static_cast<u32>(offset / 8));
            ip[8] = 64;
            ip[9] = protocol;
            put32(ip + 12, source);
            put32(ip + 16, destination);
            put16(ip + 10, fold(sum16(0, ip, ipv4_header)));
            std::memcpy(ip + ipv4_header, payload + offset, part);
            queue(std::move(f));
            offset += part;
        } while (offset < size);
    }

    void emit_udp(u32 source, u16 source_port, u32 destination, u16 destination_port, const u8 *data, size_t size,
                  bool broadcast = false) {
        std::vector<u8> d(8 + size);
        put16(d.data(), source_port);
        put16(d.data() + 2, destination_port);
        put16(d.data() + 4, static_cast<u32>(d.size()));
        std::memcpy(d.data() + 8, data, size);
        u16 sum = transport_checksum(proto_udp, source, destination, d.data(), d.size());
        put16(d.data() + 6, sum ? sum : 0xffff);
        emit_ipv4(proto_udp, source, destination, d.data(), d.size(), broadcast);
    }

    void emit_tcp(u32 source, u16 source_port, u32 destination, u16 destination_port, u32 seq, u32 ack, u8 flags,
                  u16 window, const u8 *data, size_t size, bool mss_option = false) {
        const size_t header = mss_option ? 24 : 20;
        std::vector<u8> s(header + size);
        put16(s.data(), source_port);
        put16(s.data() + 2, destination_port);
        put32(s.data() + 4, seq);
        put32(s.data() + 8, ack);
        s[12] = static_cast<u8>((header / 4) << 4);
        s[13] = flags;
        put16(s.data() + 14, window);
        if (mss_option) {
            s[20] = 2;
            s[21] = 4;
            put16(s.data() + 22, tcp_mss);
        }
        if (size) std::memcpy(s.data() + header, data, size);
        put16(s.data() + 16, transport_checksum(proto_tcp, source, destination, s.data(), s.size()));
        emit_ipv4(proto_tcp, source, destination, s.data(), s.size());
    }

    void emit_tcp(const tcp_connection &c, u32 seq, u8 flags, const u8 *data = nullptr, size_t size = 0,
                  bool mss_option = false) {
        emit_tcp(c.remote, c.remote_port, c.guest, c.guest_port, seq, c.rcv_nxt, flags, c.window(), data, size,
                 mss_option);
    }

    void frame(const u8 *f, size_t size) {
        ++counters.frames_from_guest;
        if (size < ethernet_header) return drop();
        const bool to_us = std::memcmp(f, router_mac, 6) == 0 || (f[0] & 1);
        if (!to_us) return drop();
        if (!(f[6] & 1)) {
            std::memcpy(guest_mac, f + 6, 6);
            guest_known = true;
        }
        switch (get16(f + 12)) {
            case 0x0806: return arp(f + ethernet_header, size - ethernet_header);
            case 0x0800: return ipv4(f + ethernet_header, size - ethernet_header);
            default:
                report_unmodelled("network router", "frames of this EtherType dropped", get16(f + 12));
                return drop();
        }
    }

    void drop() { ++counters.frames_dropped; }

    void arp(const u8 *p, size_t size) {
        if (size < 28 || get16(p) != 1 || get16(p + 2) != 0x0800 || p[4] != 6 || p[5] != 4) return drop();
        const u32 target = get32(p + 24);
        if (get16(p + 6) != 1 || (target != router_address && target != host_address)) return;
        std::vector<u8> f(ethernet_header + 28);
        std::memcpy(f.data(), p + 8, 6);
        std::memcpy(f.data() + 6, router_mac, 6);
        put16(f.data() + 12, 0x0806);
        u8 *a = f.data() + ethernet_header;
        put16(a, 1);
        put16(a + 2, 0x0800);
        a[4] = 6;
        a[5] = 4;
        put16(a + 6, 2);
        std::memcpy(a + 8, router_mac, 6);
        put32(a + 14, target);
        std::memcpy(a + 18, p + 8, 10); // the asker's hardware and protocol addresses
        queue(std::move(f));
    }

    void ipv4(const u8 *p, size_t size) {
        if (size < ipv4_header || (p[0] >> 4) != 4) return drop();
        const size_t header = static_cast<size_t>(p[0] & 15) * 4, total = get16(p + 2);
        if (header < ipv4_header || total < header || total > size) return drop();
        const u32 source = get32(p + 12);
        if ((source & 0xffffff00) == network && source != router_address && source != host_address &&
            source != (network | 0xff))
            guest_ip = source;
        const u32 flags = get16(p + 6);
        if (flags & 0x3fff) return fragment(p, header, total);
        packet(p[9], source, get32(p + 16), p + header, total - header);
    }

    void fragment(const u8 *p, size_t header, size_t total) {
        const u32 flags = get16(p + 6), offset = (flags & 0x1fff) * 8, end = offset + static_cast<u32>(total - header);
        if (end > 0xffff) return drop();
        const u32 source = get32(p + 12), destination = get32(p + 16);
        const u16 id = get16(p + 4);
        auto set = std::find_if(reassembly.begin(), reassembly.end(), [&](const fragments &r) {
            return r.source == source && r.destination == destination && r.id == id && r.protocol == p[9];
        });
        if (set == reassembly.end()) {
            if (reassembly.size() >= 64) reassembly.erase(reassembly.begin());
            reassembly.push_back({source, destination, id, p[9], {}, {}, 0, clock_type::now()});
            set = reassembly.end() - 1;
        }
        if (set->data.size() < end) set->data.resize(end);
        std::memcpy(set->data.data() + offset, p + header, end - offset);
        set->pieces.emplace_back(offset, end);
        if (!(flags & 0x2000)) set->total = end;
        if (!set->total) return;
        std::sort(set->pieces.begin(), set->pieces.end());
        u32 covered = 0;
        for (const auto &[b, e] : set->pieces) {
            if (b > covered) return;
            covered = std::max(covered, e);
        }
        if (covered < set->total) return;
        const fragments whole = std::move(*set);
        reassembly.erase(set);
        packet(whole.protocol, whole.source, whole.destination, whole.data.data(), whole.total);
    }

    void packet(u8 protocol, u32 source, u32 destination, const u8 *p, size_t size) {
        switch (protocol) {
            case proto_icmp: return icmp(source, destination, p, size);
            case proto_udp: return udp_out(source, destination, p, size);
            case proto_tcp: return tcp_segment(source, destination, p, size);
            default:
                report_unmodelled("network router", "IP packets of this protocol dropped", protocol);
                return drop();
        }
    }

    void icmp(u32 source, u32 destination, const u8 *p, size_t size) {
        if (size < 8) return drop();
        if (p[0] != 8 || (destination != router_address && destination != host_address)) {
            report_unmodelled("network router", p[0] == 8 ? "ICMP echo beyond the router dropped" : "ICMP of this type dropped",
                              p[0]);
            return drop();
        }
        std::vector<u8> reply(p, p + size);
        reply[0] = 0;
        put16(reply.data() + 2, 0);
        put16(reply.data() + 2, fold(sum16(0, reply.data(), reply.size())));
        emit_ipv4(proto_icmp, destination, source, reply.data(), reply.size());
    }

    void udp_out(u32 source, u32 destination, const u8 *p, size_t size) {
        if (size < 8) return drop();
        const u16 source_port = get16(p), destination_port = get16(p + 2);
        const size_t length = std::min<size_t>(get16(p + 4), size);
        if (length < 8) return drop();
        const u8 *data = p + 8;
        const size_t data_size = length - 8;
        if (destination_port == 67) return dhcp(data, data_size);
        if (destination == router_address && destination_port == 53) return dns(source_port, data, data_size);
        if (destination == broadcast_all || destination == broadcast_net ||
            ((destination & 0xffffff00) == network && destination != host_address))
            return drop();
        udp_binding *b = binding(source_port);
        if (!b) return drop();
        const sockaddr_in to = socket_address(destination == host_address ? INADDR_LOOPBACK : destination, destination_port);
        sendto(b->s, reinterpret_cast<const char *>(data), static_cast<int>(data_size), 0, reinterpret_cast<const sockaddr *>(&to),
               sizeof to);
        b->last = clock_type::now();
        ++counters.udp_datagrams_out;
    }

    udp_binding *binding(u16 guest_port) {
        for (auto &b : udp)
            if (b.guest_port == guest_port) return &b;
        const socket_t s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (s == no_socket) return nullptr;
        set_nonblocking(s);
        no_connection_reset(s);
        sockaddr_in at = socket_address(INADDR_ANY, guest_port);
        if (bind(s, reinterpret_cast<const sockaddr *>(&at), sizeof at) != 0) {
            at.sin_port = 0;
            if (bind(s, reinterpret_cast<const sockaddr *>(&at), sizeof at) != 0) {
                close_socket(s);
                return nullptr;
            }
        }
        udp.push_back({guest_port, s, clock_type::now()});
        poke();
        return &udp.back();
    }

    void udp_in(udp_binding &b) {
        u8 buffer[65536];
        for (;;) {
            sockaddr_in from{};
            socklen_t from_size = sizeof from;
            const auto got = recvfrom(b.s, reinterpret_cast<char *>(buffer), static_cast<int>(sizeof buffer), 0,
                                      reinterpret_cast<sockaddr *>(&from), &from_size);
            if (got < 0) return;
            u32 source = ntohl(from.sin_addr.s_addr);
            if ((source >> 24) == 127) source = host_address;
            b.last = clock_type::now();
            ++counters.udp_datagrams_in;
            emit_udp(source, ntohs(from.sin_port), guest_ip, b.guest_port, buffer, static_cast<size_t>(got));
            // A DNS server's answer is a lookup, not play: it does not make the machine online.
            if (ntohs(from.sin_port) != 53) note_outside(b.last);
            if (to_guest_bytes > guest_queue_limit) return;
        }
    }

    [[nodiscard]] u32 dns_server() const {
        const u32 configured = cable.dns_server.load(std::memory_order_relaxed);
        return configured ? configured : router_address;
    }

    void dhcp(const u8 *p, size_t size) {
        if (size < 240 || p[0] != 1 || p[1] != 1 || p[2] != 6 || get32(p + 236) != 0x63825363) return drop();
        u8 type = 0;
        u32 requested = 0;
        for (size_t i = 240; i < size && p[i] != 255;) {
            if (p[i] == 0) { ++i; continue; }
            if (i + 1 >= size || i + 2 + p[i + 1] > size) break;
            const u8 code = p[i], length = p[i + 1];
            if (code == 53 && length == 1) type = p[i + 2];
            if (code == 50 && length == 4) requested = get32(p + i + 2);
            i += 2 + length;
        }
        const u32 client = get32(p + 12);
        u8 reply;
        switch (type) {
            case 1: reply = 2; break; // DISCOVER: OFFER
            case 3: reply = (!requested || requested == guest_address) && (!client || client == guest_address) ? 5 : 6;
                break; // REQUEST: ACK, or NAK for another address
            case 8: reply = 5; break; // INFORM: ACK, no address
            default: return; // RELEASE, DECLINE
        }
        std::vector<u8> r(300);
        r[0] = 2;
        r[1] = 1;
        r[2] = 6;
        std::memcpy(r.data() + 4, p + 4, 4); // xid
        std::memcpy(r.data() + 10, p + 10, 2); // flags
        std::memcpy(r.data() + 12, p + 12, 4); // ciaddr
        if (reply != 6 && type != 8) put32(r.data() + 16, guest_address);
        put32(r.data() + 20, router_address);
        std::memcpy(r.data() + 28, p + 28, 16); // chaddr
        put32(r.data() + 236, 0x63825363);
        size_t o = 240;
        const auto option = [&](u8 code, u32 value, u8 length) {
            r[o++] = code;
            r[o++] = length;
            for (int i = length - 1; i >= 0; --i) r[o++] = static_cast<u8>(value >> (8 * i));
        };
        option(53, reply, 1);
        option(54, router_address, 4);
        if (reply != 6) {
            if (type != 8) option(51, 86400, 4);
            option(1, 0xffffff00, 4);
            option(3, router_address, 4);
            option(6, dns_server(), 4);
            option(28, broadcast_net, 4);
        }
        r[o++] = 255;
        if (reply == 5 && type != 8) {
            guest_ip = guest_address;
            const u32 dns = dns_server();
            std::fprintf(stderr, "[net] DHCP: the guest is %u.%u.%u.%u, DNS %u.%u.%u.%u\n", guest_address >> 24,
                         (guest_address >> 16) & 0xff, (guest_address >> 8) & 0xff, guest_address & 0xff, dns >> 24,
                         (dns >> 16) & 0xff, (dns >> 8) & 0xff, dns & 0xff);
        }
        const bool broadcast = !client || reply == 6;
        emit_udp(router_address, 67, broadcast ? broadcast_all : client, 68, r.data(), r.size(), broadcast);
    }

    void dns(u16 guest_port, const u8 *p, size_t size) {
        ++counters.dns_queries;
        if (size < 12 || (p[2] & 0x80) || get16(p + 4) != 1) return drop();
        dns_lookup q;
        size_t i = 12;
        while (i < size && p[i]) {
            const u8 length = p[i];
            if (length > 63 || i + 1 + length >= size || q.name.size() + length > 253) return drop();
            if (!q.name.empty()) q.name += '.';
            q.name.append(reinterpret_cast<const char *>(p + i + 1), length);
            i += 1 + length;
        }
        if (i + 5 > size) return drop();
        q.type = get16(p + i + 1);
        q.query.assign(p, p + i + 5);
        q.guest_port = guest_port;
        std::lock_guard<std::mutex> hold(resolver_lock);
        lookups.push_back(std::move(q));
        resolver_wake.notify_one();
    }

    void resolve() {
        for (;;) {
            dns_lookup q;
            {
                std::unique_lock<std::mutex> hold(resolver_lock);
                resolver_wake.wait(hold, [&] { return quit.load() || !lookups.empty(); });
                if (quit.load()) return;
                q = std::move(lookups.front());
                lookups.pop_front();
            }
            if (q.type == 1) {
                addrinfo hints{}, *found = nullptr;
                hints.ai_family = AF_INET;
                const int e = getaddrinfo(q.name.c_str(), nullptr, &hints, &found);
                if (e == 0) {
                    for (const addrinfo *a = found; a; a = a->ai_next) {
                        u32 address = ntohl(reinterpret_cast<const sockaddr_in *>(a->ai_addr)->sin_addr.s_addr);
                        if ((address >> 24) == 127) address = host_address;
                        if (std::find(q.addresses.begin(), q.addresses.end(), address) == q.addresses.end())
                            q.addresses.push_back(address);
                    }
                    freeaddrinfo(found);
                } else {
                    q.rcode = e == EAI_NONAME ? 3 : 2; // NXDOMAIN, else SERVFAIL
                }
            }
            {
                std::lock_guard<std::mutex> hold(resolver_lock);
                answers.push_back(std::move(q));
            }
            poke();
        }
    }

    void dns_answers() {
        std::deque<dns_lookup> done;
        {
            std::lock_guard<std::mutex> hold(resolver_lock);
            done.swap(answers);
        }
        for (auto &q : done) {
            std::vector<u8> r = q.query;
            r[2] = static_cast<u8>(0x80 | (q.query[2] & 0x01)); // a response; RD as asked
            r[3] = static_cast<u8>(0x80 | q.rcode); // RA
            put16(r.data() + 6, static_cast<u32>(q.addresses.size()));
            put16(r.data() + 8, 0);
            put16(r.data() + 10, 0);
            for (u32 address : q.addresses) {
                const u8 record[16] = {0xc0, 0x0c, 0, 1, 0, 1, 0, 0, 0, 60, 0, 4, static_cast<u8>(address >> 24), static_cast<u8>(address >> 16),
                                       static_cast<u8>(address >> 8), static_cast<u8>(address)};
                r.insert(r.end(), record, record + sizeof record);
            }
            emit_udp(router_address, 53, guest_ip, q.guest_port, r.data(), r.size());
        }
    }

    tcp_connection *find(u32 remote, u16 remote_port, u16 guest_port) {
        for (auto &c : tcp)
            if (c->remote == remote && c->remote_port == remote_port && c->guest_port == guest_port) return c.get();
        return nullptr;
    }

    void tcp_segment(u32 source, u32 destination, const u8 *p, size_t size) {
        if (size < 20) return drop();
        const size_t header = static_cast<size_t>(p[12] >> 4) * 4;
        if (header < 20 || header > size) return drop();
        const u16 source_port = get16(p), destination_port = get16(p + 2);
        const u32 seq = get32(p + 4), ack = get32(p + 8);
        const u8 flags = p[13];
        const u8 *data = p + header;
        const size_t length = size - header;
        tcp_connection *c = find(destination, destination_port, source_port);
        if (!c) {
            if ((flags & (tcp_syn | tcp_ack | tcp_rst)) == tcp_syn) return open(source, destination, p, header);
            if (flags & tcp_rst) return;
            const u32 end = seq + static_cast<u32>(length) + ((flags & tcp_syn) ? 1 : 0) + ((flags & tcp_fin) ? 1 : 0);
            if (flags & tcp_ack) emit_tcp(destination, destination_port, source, source_port, ack, 0, tcp_rst, 0, nullptr, 0);
            else emit_tcp(destination, destination_port, source, source_port, 0, end, tcp_rst | tcp_ack, 0, nullptr, 0);
            return;
        }
        if (flags & tcp_rst) return close(*c);
        if (flags & tcp_syn) {
            if (c->state == tcp_connection::phase::syn_received) emit_tcp(*c, c->iss, tcp_syn | tcp_ack, nullptr, 0, true);
            return;
        }
        if (c->state == tcp_connection::phase::connecting) return;
        if (c->state == tcp_connection::phase::closed) {
            if (flags & tcp_fin) emit_tcp(*c, c->snd_nxt(), tcp_ack);
            return;
        }
        if (flags & tcp_ack) {
            if (c->state == tcp_connection::phase::syn_received) {
                if (ack != c->iss + 1) return;
                c->state = tcp_connection::phase::open;
                c->snd_una = ack;
                c->retransmit_at = {};
                c->rto = 1000;
            } else if (before(c->snd_una, ack) && !before(c->snd_nxt(), ack)) {
                const u32 advanced = ack - c->snd_una, taken = std::min(advanced, c->sent);
                c->inbound.erase(c->inbound.begin(), c->inbound.begin() + taken);
                c->sent -= taken;
                c->snd_una += taken;
                if (advanced > taken) {
                    c->fin_acked = true;
                    c->fin_sent = false;
                    c->snd_una += 1;
                }
                c->rto = 1000;
                c->retransmit_at = c->sent || (c->fin_sent && !c->fin_acked) ? clock_type::now() + milliseconds(c->rto)
                                                                             : time_point{};
            }
            c->guest_window = get16(p + 14);
        }
        if (length || (flags & tcp_fin)) {
            if (seq == c->rcv_nxt && !c->guest_fin) {
                const size_t take = std::min(length, tcp_buffer - c->outbound.size());
                c->outbound.insert(c->outbound.end(), data, data + take);
                c->rcv_nxt += static_cast<u32>(take);
                if ((flags & tcp_fin) && take == length) {
                    c->guest_fin = true;
                    c->rcv_nxt += 1;
                }
            }
            emit_tcp(*c, c->snd_nxt(), tcp_ack);
        }
        flush(*c);
        to_guest_data(*c);
        settle(*c);
        poke();
    }

    void open(u32 guest, u32 remote, const u8 *p, size_t header) {
        auto c = std::make_unique<tcp_connection>();
        c->guest = guest;
        c->remote = remote;
        c->guest_port = get16(p);
        c->remote_port = get16(p + 2);
        c->rcv_nxt = get32(p + 4) + 1;
        c->guest_window = get16(p + 14);
        c->iss = rng();
        c->snd_una = c->iss;
        for (size_t i = 20; i < header;) { // MSS option
            const u8 kind = p[i];
            if (kind == 0) break;
            if (kind == 1) { ++i; continue; }
            if (i + 1 >= header || p[i + 1] < 2) break;
            if (kind == 2 && p[i + 1] == 4 && i + 4 <= header) c->mss = std::min<u16>(get16(p + i + 2), tcp_mss);
            i += p[i + 1];
        }
        if ((remote & 0xffffff00) == network && remote != host_address) {
            emit_tcp(remote, c->remote_port, guest, c->guest_port, 0, c->rcv_nxt, tcp_rst | tcp_ack, 0, nullptr, 0);
            return;
        }
        c->s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (c->s == no_socket) return;
        set_nonblocking(c->s);
        no_sigpipe(c->s);
        int on = 1;
        setsockopt(c->s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char *>(&on), sizeof on);
        const sockaddr_in to = socket_address(remote == host_address ? INADDR_LOOPBACK : remote, c->remote_port);
        ++counters.tcp_connections;
        if (connect(c->s, reinterpret_cast<const sockaddr *>(&to), sizeof to) == 0) {
            connected(*c);
        } else if (!connecting(last_error())) {
            emit_tcp(remote, c->remote_port, guest, c->guest_port, 0, c->rcv_nxt, tcp_rst | tcp_ack, 0, nullptr, 0);
            close_socket(c->s);
            return;
        }
        tcp.push_back(std::move(c));
        poke();
    }

    void connected(tcp_connection &c) {
        c.state = tcp_connection::phase::syn_received;
        emit_tcp(c, c.iss, tcp_syn | tcp_ack, nullptr, 0, true);
        c.retransmit_at = clock_type::now() + milliseconds(c.rto);
    }

    void flush(tcp_connection &c) {
        while (!c.outbound.empty()) {
            const auto put = ::send(c.s, reinterpret_cast<const char *>(c.outbound.data()), static_cast<int>(c.outbound.size()),
                                    send_flags);
            if (put <= 0) {
                if (put < 0 && !would_block(last_error())) return reset(c);
                break;
            }
            c.outbound.erase(c.outbound.begin(), c.outbound.begin() + put);
        }
        if (c.guest_fin && c.outbound.empty() && !c.host_shut) {
            shutdown(c.s, shut_write);
            c.host_shut = true;
        }
    }

    // One byte past a closed window, as a probe.
    void to_guest_data(tcp_connection &c) {
        if (c.state != tcp_connection::phase::open) return;
        const u32 window = std::max<u32>(c.guest_window, c.sent ? 0 : 1);
        bool sent_any = false;
        while (c.sent < c.inbound.size() && c.sent < window) {
            const u32 part = std::min<u32>({c.mss, static_cast<u32>(c.inbound.size()) - c.sent, window - c.sent});
            const bool last = c.sent + part == c.inbound.size();
            emit_tcp(c, c.snd_una + c.sent, tcp_ack | (last ? tcp_psh : 0), c.inbound.data() + c.sent, part);
            c.sent += part;
            sent_any = true;
        }
        if (sent_any) note_outside(clock_type::now());
        if (c.host_eof && !c.fin_sent && !c.fin_acked && c.sent == c.inbound.size()) {
            emit_tcp(c, c.snd_una + c.sent, tcp_fin | tcp_ack);
            c.fin_sent = true;
            sent_any = true;
        }
        if (sent_any && c.retransmit_at == time_point{}) c.retransmit_at = clock_type::now() + milliseconds(c.rto);
    }

    void settle(tcp_connection &c) {
        if (c.state == tcp_connection::phase::open && c.fin_acked && c.guest_fin && c.outbound.empty()) {
            close_socket(c.s);
            c.s = no_socket;
            c.state = tcp_connection::phase::closed;
            c.linger_until = clock_type::now() + milliseconds(10000);
        }
    }

    void reset(tcp_connection &c) {
        emit_tcp(c, c.snd_nxt(), tcp_rst | tcp_ack);
        close(c);
    }

    void close(tcp_connection &c) {
        if (c.s != no_socket) close_socket(c.s);
        c.s = no_socket;
        c.state = tcp_connection::phase::closed;
        c.linger_until = clock_type::now();
    }

    void tcp_ready(tcp_connection &c, short revents) {
        if (c.state == tcp_connection::phase::connecting) {
            if (!(revents & (POLLOUT | POLLERR | POLLHUP))) return;
            int error = 0;
            socklen_t error_size = sizeof error;
            getsockopt(c.s, SOL_SOCKET, SO_ERROR, reinterpret_cast<char *>(&error), &error_size);
            if (error || (revents & POLLERR)) {
                emit_tcp(c.remote, c.remote_port, c.guest, c.guest_port, 0, c.rcv_nxt, tcp_rst | tcp_ack, 0, nullptr, 0);
                return close(c);
            }
            return connected(c);
        }
        if (c.state != tcp_connection::phase::open && c.state != tcp_connection::phase::syn_received) return;
        if ((revents & (POLLIN | POLLHUP | POLLERR)) && !c.host_eof) {
            while (c.inbound.size() < tcp_buffer) {
                const size_t was = c.inbound.size(), room = std::min<size_t>(tcp_buffer - was, 65536);
                c.inbound.resize(was + room);
                const auto got = recv(c.s, reinterpret_cast<char *>(c.inbound.data() + was), static_cast<int>(room), 0);
                c.inbound.resize(was + (got > 0 ? static_cast<size_t>(got) : 0));
                if (got == 0) {
                    c.host_eof = true;
                    break;
                }
                if (got < 0) {
                    if (!would_block(last_error())) return reset(c);
                    break;
                }
            }
        }
        if (revents & POLLOUT) flush(c);
        to_guest_data(c);
        settle(c);
    }

    void tcp_timers(time_point now) {
        for (auto &p : tcp) {
            tcp_connection &c = *p;
            if (c.retransmit_at == time_point{} || now < c.retransmit_at) continue;
            const bool waiting = c.state == tcp_connection::phase::syn_received ||
                                 (c.state == tcp_connection::phase::open && (c.sent || c.fin_sent || c.sent < c.inbound.size()));
            if (!waiting) {
                c.retransmit_at = {};
                continue;
            }
            if (c.state == tcp_connection::phase::syn_received) {
                emit_tcp(c, c.iss, tcp_syn | tcp_ack, nullptr, 0, true);
            } else if (c.state == tcp_connection::phase::open && (c.sent || c.fin_sent)) {
                c.sent = 0;
                c.fin_sent = false;
                to_guest_data(c);
            } else if (c.state == tcp_connection::phase::open && c.sent < c.inbound.size()) {
                to_guest_data(c);
            }
            c.rto = std::min(c.rto * 2, 16000);
            c.retransmit_at = now + milliseconds(c.rto);
        }
        tcp.erase(std::remove_if(tcp.begin(), tcp.end(),
                                 [&](const auto &c) {
                                     return c->state == tcp_connection::phase::closed && now >= c->linger_until;
                                 }),
                  tcp.end());
    }

    void run() {
        std::vector<pollfd> fds;
        bool was_plugged = false;
        while (!quit.load()) {
            fds.clear();
            {
                std::lock_guard<std::mutex> hold(lock);
                fds.push_back({wake_socket, POLLIN, 0});
                const bool room = to_guest_bytes < guest_queue_limit;
                for (const auto &b : udp)
                    if (room) fds.push_back({b.s, POLLIN, 0});
                for (const auto &c : tcp) {
                    if (c->s == no_socket) continue;
                    short events = 0;
                    if (c->state == tcp_connection::phase::connecting) events = POLLOUT;
                    else {
                        if (!c->host_eof && c->inbound.size() < tcp_buffer && room) events |= POLLIN;
                        if (!c->outbound.empty()) events |= POLLOUT;
                    }
                    if (events) fds.push_back({c->s, events, 0});
                }
            }
            poll_sockets(fds.data(), fds.size(), was_plugged ? 1 : 20);
            std::lock_guard<std::mutex> hold(lock);
            if (fds[0].revents & POLLIN) {
                char drain[64];
                while (recv(wake_socket, drain, sizeof drain, 0) > 0) {}
            }
            u32 size;
            const u8 *f = cable.to_host.front(size);
            const bool plugged = cable.plugged.load(std::memory_order_acquire), changed = plugged != was_plugged;
            if (changed) {
                forget();
                fine_timer(plugged);
                was_plugged = plugged;
            }
            for (; f; f = cable.to_host.front(size)) {
                if (plugged) frame(f, size);
                cable.to_host.pop();
            }
            if (!plugged) continue;
            for (size_t i = 1; i < fds.size() && !changed; ++i) {
                if (!fds[i].revents) continue;
                bool handled = false;
                for (auto &b : udp)
                    if (b.s == fds[i].fd) {
                        udp_in(b);
                        handled = true;
                        break;
                    }
                if (handled) continue;
                for (auto &c : tcp)
                    if (c->s == fds[i].fd) {
                        tcp_ready(*c, fds[i].revents);
                        break;
                    }
            }
            dns_answers();
            const time_point now = clock_type::now();
            tcp_timers(now);
            udp.erase(std::remove_if(udp.begin(), udp.end(),
                                     [&](const udp_binding &b) {
                                         if (now - b.last < milliseconds(180000)) return false;
                                         close_socket(b.s);
                                         return true;
                                     }),
                      udp.end());
            reassembly.erase(std::remove_if(reassembly.begin(), reassembly.end(),
                                            [&](const fragments &f) { return now - f.started > milliseconds(30000); }),
                             reassembly.end());
            deliver();
        }
        if (was_plugged) fine_timer(false);
    }

    void deliver() {
        while (!to_guest.empty()) {
            const std::vector<u8> &f = to_guest.front();
            if (f.size() <= NET::link::frame_limit && !cable.to_guest.push(f.data(), f.size())) return;
            to_guest_bytes -= f.size();
            to_guest.pop_front();
        }
    }

    void forget() {
        for (auto &b : udp) close_socket(b.s);
        for (auto &c : tcp)
            if (c->s != no_socket) close_socket(c->s);
        udp.clear();
        tcp.clear();
        reassembly.clear();
        to_guest.clear();
        to_guest_bytes = 0;
        guest_known = false;
        guest_ip = guest_address;
        std::lock_guard<std::mutex> hold(resolver_lock);
        lookups.clear();
        answers.clear();
    }

    bool open_sockets() {
#ifdef _WIN32
        WSADATA data;
        if (WSAStartup(MAKEWORD(2, 2), &data) != 0) return false;
#endif
        sockets_ready = true;
        wake_socket = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (wake_socket == no_socket) return false;
        wake_address = socket_address(INADDR_LOOPBACK, 0);
        socklen_t size = sizeof wake_address;
        if (bind(wake_socket, reinterpret_cast<const sockaddr *>(&wake_address), sizeof wake_address) != 0 ||
            getsockname(wake_socket, reinterpret_cast<sockaddr *>(&wake_address), &size) != 0)
            return false;
        set_nonblocking(wake_socket);
        return true;
    }

    void stop() {
        quit.store(true);
        {
            std::lock_guard<std::mutex> hold(resolver_lock);
            resolver_wake.notify_all();
        }
        poke();
        if (host_thread.joinable()) host_thread.join();
        if (resolver_thread.joinable()) resolver_thread.join();
        for (auto &b : udp) close_socket(b.s);
        for (auto &c : tcp)
            if (c->s != no_socket) close_socket(c->s);
        udp.clear();
        tcp.clear();
        if (wake_socket != no_socket) close_socket(wake_socket);
        wake_socket = no_socket;
#ifdef _WIN32
        if (sockets_ready) WSACleanup();
#endif
        sockets_ready = false;
    }
};

router::router(NET::link &cable) : state(std::make_unique<impl>(cable)) {}

router::~router() {
    state->stop();
    const statistics &c = state->counters;
    if (c.frames_from_guest)
        std::fprintf(stderr,
                     "[net] router: %llu frames from the guest, %llu to it, %llu dropped; UDP %llu out, %llu in; "
                     "%llu TCP connections; %llu DNS questions\n",
                     static_cast<unsigned long long>(c.frames_from_guest), static_cast<unsigned long long>(c.frames_to_guest),
                     static_cast<unsigned long long>(c.frames_dropped), static_cast<unsigned long long>(c.udp_datagrams_out),
                     static_cast<unsigned long long>(c.udp_datagrams_in), static_cast<unsigned long long>(c.tcp_connections),
                     static_cast<unsigned long long>(c.dns_queries));
}

bool router::start() {
    if (state->started) return true;
    if (!state->open_sockets()) {
        std::fprintf(stderr, "[net] the host's sockets are unavailable: no network\n");
        state->stop();
        return false;
    }
    state->started = true;
    state->resolver_thread = std::thread([this] { state->resolve(); });
    state->host_thread = std::thread([this] { state->run(); });
    return true;
}

router::statistics router::stats() const {
    std::lock_guard<std::mutex> hold(state->lock);
    return state->counters;
}

i64 router::last_outside_ns() const { return state->outside_at.load(std::memory_order_relaxed); }

} // namespace NET
