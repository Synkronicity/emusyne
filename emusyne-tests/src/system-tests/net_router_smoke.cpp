// The user-mode network router (emusyne-host/net/router) against servers on the host's loopback,
// the test as the machine's end of the link: DHCP, ARP, ICMP echo, DNS, UDP (fragmented both
// ways), a TCP connection's whole life and the cable going out and in.
#include "net/router.h"

#include <chrono>
#include <cstdio>
#include <memory>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
using socket_t = SOCKET;
static void close_socket(socket_t s) { closesocket(s); }
static void nonblocking(socket_t s) { u_long on = 1; ioctlsocket(s, FIONBIO, &on); }
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
using socket_t = int;
static void close_socket(socket_t s) { ::close(s); }
static void nonblocking(socket_t s) { fcntl(s, F_SETFL, fcntl(s, F_GETFL, 0) | O_NONBLOCK); }
#endif

namespace {
int failures = 0;
void check(bool ok, const char *what) {
    if (!ok) {
        ++failures;
        std::printf("FAIL: %s\n", what);
    }
}

u16 get16(const u8 *p) { return u16(p[0] << 8 | p[1]); }
u32 get32(const u8 *p) { return u32(p[0]) << 24 | u32(p[1]) << 16 | u32(p[2]) << 8 | p[3]; }
void put16(u8 *p, u32 v) { p[0] = u8(v >> 8); p[1] = u8(v); }
void put32(u8 *p, u32 v) { p[0] = u8(v >> 24); p[1] = u8(v >> 16); p[2] = u8(v >> 8); p[3] = u8(v); }

u16 fold(u32 sum) {
    while (sum >> 16) sum = (sum & 0xffff) + (sum >> 16);
    return u16(~sum);
}

u32 sum16(u32 sum, const u8 *p, size_t n) {
    for (; n > 1; p += 2, n -= 2) sum += get16(p);
    if (n) sum += u32(p[0]) << 8;
    return sum;
}

const u8 guest_mac[6] = {0x00, 0x50, 0xf2, 0x11, 0x22, 0x33};
constexpr u32 guest = NET::router::guest_address, gateway = NET::router::router_address, host = NET::router::host_address;

// An Ethernet frame holding an IPv4 packet; fragment: offset in bytes and more-fragments.
std::vector<u8> ip_frame(u8 protocol, u32 source, u32 destination, const std::vector<u8> &payload, u16 id = 1,
                         u32 offset = 0, bool more = false, bool broadcast = false) {
    std::vector<u8> f(14 + 20 + payload.size());
    if (broadcast) std::memset(f.data(), 0xff, 6);
    else std::memcpy(f.data(), NET::router::router_mac, 6);
    std::memcpy(f.data() + 6, guest_mac, 6);
    put16(f.data() + 12, 0x0800);
    u8 *ip = f.data() + 14;
    ip[0] = 0x45;
    put16(ip + 2, u32(20 + payload.size()));
    put16(ip + 4, id);
    put16(ip + 6, (more ? 0x2000 : 0) | (offset / 8));
    ip[8] = 64;
    ip[9] = protocol;
    put32(ip + 12, source);
    put32(ip + 16, destination);
    put16(ip + 10, fold(sum16(0, ip, 20)));
    std::memcpy(ip + 20, payload.data(), payload.size());
    return f;
}

u16 transport_sum(u8 protocol, u32 source, u32 destination, const std::vector<u8> &s) {
    u8 pseudo[12];
    put32(pseudo, source);
    put32(pseudo + 4, destination);
    pseudo[8] = 0;
    pseudo[9] = protocol;
    put16(pseudo + 10, u32(s.size()));
    return fold(sum16(sum16(0, pseudo, 12), s.data(), s.size()));
}

std::vector<u8> udp(u32 source, u16 source_port, u32 destination, u16 destination_port, const std::vector<u8> &data) {
    std::vector<u8> d(8 + data.size());
    put16(d.data(), source_port);
    put16(d.data() + 2, destination_port);
    put16(d.data() + 4, u32(d.size()));
    std::memcpy(d.data() + 8, data.data(), data.size());
    put16(d.data() + 6, transport_sum(17, source, destination, d));
    return d;
}

std::vector<u8> tcp(u16 source_port, u32 destination, u16 destination_port, u32 seq, u32 ack, u8 flags,
                    const std::string &data = {}) {
    std::vector<u8> s(20 + data.size());
    put16(s.data(), source_port);
    put16(s.data() + 2, destination_port);
    put32(s.data() + 4, seq);
    put32(s.data() + 8, ack);
    s[12] = 5 << 4;
    s[13] = flags;
    put16(s.data() + 14, 8192);
    std::memcpy(s.data() + 20, data.data(), data.size());
    put16(s.data() + 16, transport_sum(6, guest, destination, s));
    return s;
}

// The next frame for the guest (waiting up to two seconds), its IPv4 packet whole once
// reassembled; false when none comes.
struct packet {
    u8 protocol{};
    u32 source{}, destination{};
    std::vector<u8> payload;
    bool checksum_ok{};
};
// The machine's end of a link whose far end is a router; the cable is in.
struct machine_end {
    std::unique_ptr<NET::link> cable = std::make_unique<NET::link>();
    NET::router router{*cable};  // after the link: it goes first
    explicit machine_end(u32 dns_server = 0) {
        cable->dns_server = dns_server;
        cable->plugged = true;
    }

    bool start() { return router.start(); }
    void send(const u8 *frame, size_t size) {
        if (size > NET::link::frame_limit) return check(false, "a test frame fits Ethernet");
        while (!cable->to_host.push(frame, size)) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    bool receive(std::vector<u8> &f) {
        u32 size;
        const u8 *frame = cable->to_guest.front(size);
        if (!frame) return false;
        f.assign(frame, frame + size);
        cable->to_guest.pop();
        return true;
    }

    [[nodiscard]] NET::router::statistics stats() const { return router.stats(); }
};

bool next_frame(machine_end &r, std::vector<u8> &f) {
    for (int i = 0; i < 400; ++i) {
        if (r.receive(f)) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return false;
}

bool next_packet(machine_end &r, packet &p) {
    std::vector<u8> whole;
    std::vector<u8> f;
    while (next_frame(r, f)) {
        if (f.size() < 34 || get16(f.data() + 12) != 0x0800) continue;
        const u8 *ip = f.data() + 14;
        const size_t total = get16(ip + 2);
        const u32 flags = get16(ip + 6);
        p.checksum_ok = fold(sum16(0, ip, 20)) == 0;
        p.protocol = ip[9];
        p.source = get32(ip + 12);
        p.destination = get32(ip + 16);
        const u32 offset = (flags & 0x1fff) * 8;
        if (whole.size() < offset + total - 20) whole.resize(offset + total - 20);
        std::memcpy(whole.data() + offset, ip + 20, total - 20);
        if (!(flags & 0x2000)) {
            p.payload = whole;
            return true;
        }
    }
    return false;
}

socket_t udp_echo_server(u16 &port) {
    socket_t s = socket(AF_INET, SOCK_DGRAM, 0);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    bind(s, reinterpret_cast<sockaddr *>(&a), sizeof a);
    socklen_t n = sizeof a;
    getsockname(s, reinterpret_cast<sockaddr *>(&a), &n);
    port = ntohs(a.sin_port);
    return s;
}

socket_t tcp_listener(u16 &port) {
    socket_t s = socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    bind(s, reinterpret_cast<sockaddr *>(&a), sizeof a);
    listen(s, 1);
    socklen_t n = sizeof a;
    getsockname(s, reinterpret_cast<sockaddr *>(&a), &n);
    port = ntohs(a.sin_port);
    return s;
}

std::vector<u8> dhcp_message(u8 type, u32 requested) {
    std::vector<u8> d(300);
    d[0] = 1;
    d[1] = 1;
    d[2] = 6;
    put32(d.data() + 4, 0x12345678);
    put16(d.data() + 10, 0x8000);
    std::memcpy(d.data() + 28, guest_mac, 6);
    put32(d.data() + 236, 0x63825363);
    size_t o = 240;
    d[o++] = 53;
    d[o++] = 1;
    d[o++] = type;
    if (requested) {
        d[o++] = 50;
        d[o++] = 4;
        put32(d.data() + o, requested);
        o += 4;
    }
    d[o] = 255;
    return d;
}

// A DHCP reply's message type, its offered address and its DNS server option.
bool dhcp_reply(const packet &p, u8 &type, u32 &address, u32 &dns) {
    if (p.protocol != 17 || p.payload.size() < 8 + 240 || get16(p.payload.data() + 2) != 68) return false;
    const u8 *d = p.payload.data() + 8;
    const size_t n = p.payload.size() - 8;
    address = get32(d + 16);
    type = 0;
    dns = 0;
    for (size_t i = 240; i + 1 < n && d[i] != 255; i += 2 + d[i + 1]) {
        if (d[i] == 53) type = d[i + 2];
        if (d[i] == 6) dns = get32(d + i + 2);
    }
    return true;
}

void dhcp_arp_icmp_dns() {
    machine_end r;
    check(r.start(), "router starts");
    packet p;
    u8 type;
    u32 address, dns;
    const auto discover = ip_frame(17, 0, 0xffffffff, udp(0, 68, 0xffffffff, 67, dhcp_message(1, 0)), 1, 0, false, true);
    r.send(discover.data(), discover.size());
    check(next_packet(r, p) && dhcp_reply(p, type, address, dns) && type == 2 && address == guest && dns == gateway,
          "DHCP DISCOVER is offered .100 with the router as DNS");
    const auto request = ip_frame(17, 0, 0xffffffff, udp(0, 68, 0xffffffff, 67, dhcp_message(3, guest)), 2, 0, false, true);
    r.send(request.data(), request.size());
    check(next_packet(r, p) && dhcp_reply(p, type, address, dns) && type == 5 && address == guest, "DHCP REQUEST is acknowledged");
    const auto wrong = ip_frame(17, 0, 0xffffffff, udp(0, 68, 0xffffffff, 67, dhcp_message(3, guest + 1)), 3, 0, false, true);
    r.send(wrong.data(), wrong.size());
    check(next_packet(r, p) && dhcp_reply(p, type, address, dns) && type == 6, "DHCP REQUEST for another address is NAKed");

    std::vector<u8> arp(14 + 28);
    std::memset(arp.data(), 0xff, 6);
    std::memcpy(arp.data() + 6, guest_mac, 6);
    put16(arp.data() + 12, 0x0806);
    u8 *a = arp.data() + 14;
    put16(a, 1);
    put16(a + 2, 0x0800);
    a[4] = 6;
    a[5] = 4;
    put16(a + 6, 1);
    std::memcpy(a + 8, guest_mac, 6);
    put32(a + 14, guest);
    put32(a + 24, gateway);
    r.send(arp.data(), arp.size());
    std::vector<u8> f;
    check(next_frame(r, f) && f.size() >= 42 && get16(f.data() + 12) == 0x0806 && get16(f.data() + 20) == 2 &&
              std::memcmp(f.data() + 22, NET::router::router_mac, 6) == 0 && get32(f.data() + 28) == gateway &&
              std::memcmp(f.data(), guest_mac, 6) == 0,
          "ARP for the router is answered with its MAC");
    put32(a + 24, guest);  // a probe for the guest's own address: no answer
    r.send(arp.data(), arp.size());

    std::vector<u8> echo = {8, 0, 0, 0, 0x12, 0x34, 0, 1, 'p', 'i', 'n', 'g'};
    put16(echo.data() + 2, fold(sum16(0, echo.data(), echo.size())));
    const auto ping = ip_frame(1, guest, host, echo);
    r.send(ping.data(), ping.size());
    check(next_packet(r, p) && p.protocol == 1 && p.payload.size() == echo.size() && p.payload[0] == 0 &&
              p.source == host && fold(sum16(0, p.payload.data(), p.payload.size())) == 0 &&
              std::memcmp(p.payload.data() + 4, echo.data() + 4, 8) == 0,
          "ICMP echo to .2 is answered (and the probe for the guest's own address was not)");

    std::vector<u8> query = {0xab, 0xcd, 0x01, 0x00, 0, 1, 0, 0, 0, 0, 0, 0};
    for (const char *label : {"localhost"}) {
        query.push_back(u8(std::strlen(label)));
        query.insert(query.end(), label, label + std::strlen(label));
    }
    query.insert(query.end(), {0, 0, 1, 0, 1});
    const auto ask = ip_frame(17, guest, gateway, udp(guest, 5353, gateway, 53, query));
    r.send(ask.data(), ask.size());
    bool answered = next_packet(r, p) && p.protocol == 17 && get16(p.payload.data()) == 53 && p.payload.size() >= 8 + 12;
    if (answered) {
        const u8 *d = p.payload.data() + 8;
        answered = get16(d) == 0xabcd && (d[2] & 0x80) && (d[3] & 15) == 0 && get16(d + 6) >= 1 &&
                   get32(p.payload.data() + p.payload.size() - 4) == host;
    }
    check(answered, "DNS at the router answers localhost with the host's address, .2");
    check(r.router.last_outside_ns() == 0, "the router's own DHCP, ARP, ping and DNS answers are not data from outside");
}

void dns_setting() {
    constexpr u32 insignia = 0x2e6540af;  // 46.101.64.175
    machine_end r(insignia);
    check(r.start(), "router with a DNS setting starts");
    packet p;
    u8 type;
    u32 address, dns;
    const auto discover = ip_frame(17, 0, 0xffffffff, udp(0, 68, 0xffffffff, 67, dhcp_message(1, 0)), 1, 0, false, true);
    r.send(discover.data(), discover.size());
    check(next_packet(r, p) && dhcp_reply(p, type, address, dns) && dns == insignia, "DHCP hands out the configured DNS server");
}

void udp_round_trip() {
    machine_end r;
    check(r.start(), "router starts (UDP)");
    u16 port;
    const socket_t server = udp_echo_server(port);
    nonblocking(server);
    std::vector<u8> data(2900);
    for (size_t i = 0; i < data.size(); ++i) data[i] = u8(i * 7);
    const auto whole = udp(guest, 40001, host, port, data);
    // Two fragments, as the guest's stack would send a datagram over the MTU.
    const std::vector<u8> first(whole.begin(), whole.begin() + 1480), second(whole.begin() + 1480, whole.end());
    const auto f1 = ip_frame(17, guest, host, first, 77, 0, true), f2 = ip_frame(17, guest, host, second, 77, 1480, false);
    r.send(f2.data(), f2.size());
    r.send(f1.data(), f1.size());
    std::vector<u8> got(4000);
    sockaddr_in from{};
    socklen_t n = sizeof from;
    long size = -1;
    for (int i = 0; i < 200 && size < 0; ++i) {
        size = recvfrom(server, reinterpret_cast<char *>(got.data()), int(got.size()), 0,
                        reinterpret_cast<sockaddr *>(&from), &n);
        if (size < 0) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    got.resize(size > 0 ? size_t(size) : 0);
    check(got == data, "a fragmented guest datagram reaches the host whole");
    check(size > 0 && ntohs(from.sin_port) == 40001, "the host socket uses the guest's own port where free");
    if (size > 0)
        sendto(server, reinterpret_cast<const char *>(got.data()), int(got.size()), 0, reinterpret_cast<sockaddr *>(&from), n);
    packet p;
    check(next_packet(r, p) && p.protocol == 17 && p.source == host && p.destination == guest &&
              p.payload.size() == 8 + data.size() && get16(p.payload.data()) == port &&
              get16(p.payload.data() + 2) == 40001 && std::equal(data.begin(), data.end(), p.payload.begin() + 8) &&
              transport_sum(17, host, guest, p.payload) == 0,
          "the host's reply reaches the guest, fragmented, from .2, checksummed");
    const i64 now = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    const i64 outside = r.router.last_outside_ns();
    check(outside != 0 && now - outside < 5'000'000'000, "a datagram from outside is noted as the latest from outside");
    close_socket(server);
}

void tcp_life() {
    machine_end r;
    check(r.start(), "router starts (TCP)");
    u16 port;
    const socket_t listener = tcp_listener(port);
    const u32 iss = 1000;
    auto syn = ip_frame(6, guest, host, tcp(40002, host, port, iss, 0, 2));
    r.send(syn.data(), syn.size());
    packet p;
    const bool synack = next_packet(r, p) && p.protocol == 6 && (p.payload[13] & 0x12) == 0x12 &&
                        get32(p.payload.data() + 8) == iss + 1 && transport_sum(6, host, guest, p.payload) == 0;
    check(synack, "SYN to a listening host port gets a SYN-ACK");
    if (!synack) return;
    const u32 server_seq = get32(p.payload.data() + 4) + 1;
    socket_t accepted = accept(listener, nullptr, nullptr);
    nonblocking(accepted);
    auto ack = ip_frame(6, guest, host, tcp(40002, host, port, iss + 1, server_seq, 0x10));
    r.send(ack.data(), ack.size());
    auto data = ip_frame(6, guest, host, tcp(40002, host, port, iss + 1, server_seq, 0x18, "hello"));
    r.send(data.data(), data.size());
    check(next_packet(r, p) && p.protocol == 6 && get32(p.payload.data() + 8) == iss + 6 && p.payload.size() == 20,
          "the guest's data is acknowledged");
    char buffer[16] = {};
    long got = 0;
    for (int i = 0; i < 200 && got < 5; ++i) {
        const long n = recv(accepted, buffer + got, int(sizeof buffer - 1 - got), 0);
        if (n > 0) got += n;
        else std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    check(got == 5 && std::string(buffer, 5) == "hello", "the host reads the guest's data");
    send(accepted, "world", 5, 0);
    close_socket(accepted);
    std::string received;
    bool fin = false;
    u32 next = server_seq;
    for (int i = 0; i < 4 && !fin && next_packet(r, p); ++i) {
        if (p.protocol != 6) continue;
        const size_t header = size_t(p.payload[12] >> 4) * 4;
        if (get32(p.payload.data() + 4) == next) {
            received.append(reinterpret_cast<const char *>(p.payload.data() + header), p.payload.size() - header);
            next += u32(p.payload.size() - header);
            if (p.payload[13] & 1) {
                fin = true;
                next += 1;
            }
        }
    }
    check(received == "world" && fin, "the host's data and its close reach the guest");
    check(r.router.last_outside_ns() != 0, "TCP data from outside is noted as the latest from outside");
    auto finack = ip_frame(6, guest, host, tcp(40002, host, port, iss + 6, next, 0x11));
    r.send(finack.data(), finack.size());
    check(next_packet(r, p) && p.protocol == 6 && get32(p.payload.data() + 8) == iss + 7, "the guest's FIN is acknowledged");
    auto stray = ip_frame(6, guest, host, tcp(40003, host, port, 5, 9, 0x10));
    r.send(stray.data(), stray.size());
    check(next_packet(r, p) && p.protocol == 6 && (p.payload[13] & 4), "a segment for no connection is reset");
    const auto s = r.stats();
    check(s.tcp_connections == 1, "one TCP connection counted");
    close_socket(listener);
}

// A bulk transfer from the host through a small guest window, the guest losing one segment: the
// router goes back to it after its retransmission timeout, and every byte arrives once, in order.
void tcp_bulk() {
    machine_end r;
    check(r.start(), "router starts (bulk)");
    u16 port;
    const socket_t listener = tcp_listener(port);
    const u32 iss = 7;
    auto syn = ip_frame(6, guest, host, tcp(40010, host, port, iss, 0, 2));
    r.send(syn.data(), syn.size());
    packet p;
    if (!next_packet(r, p) || (p.payload[13] & 0x12) != 0x12) return check(false, "bulk: SYN-ACK");
    u32 next = get32(p.payload.data() + 4) + 1;
    socket_t accepted = accept(listener, nullptr, nullptr);
    nonblocking(accepted);
    auto ack = ip_frame(6, guest, host, tcp(40010, host, port, iss + 1, next, 0x10));
    r.send(ack.data(), ack.size());
    std::string sent(300000, '\0');
    for (size_t i = 0; i < sent.size(); ++i) sent[i] = char('a' + (i * 13) % 26);
    size_t written = 0;
    std::string received;
    bool fin = false, lost = false;
    for (int round = 0; round < 4000 && !fin; ++round) {
        while (written < sent.size()) {
            const long n = send(accepted, sent.data() + written, int(sent.size() - written), 0);
            if (n <= 0) break;
            written += size_t(n);
            if (written == sent.size()) close_socket(accepted);
        }
        std::vector<u8> f;
        if (!r.receive(f)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            continue;
        }
        if (f.size() < 54 || f[14 + 9] != 6) continue;
        const u8 *s = f.data() + 34;
        const size_t header = size_t(s[12] >> 4) * 4, length = get16(f.data() + 16) - 20 - header;
        if (!lost && received.size() > 100000 && length) {  // the guest misses this one
            lost = true;
            continue;
        }
        if (get32(s + 4) == next) {
            received.append(reinterpret_cast<const char *>(s + header), length);
            next += u32(length);
            if (s[13] & 1) {
                fin = true;
                next += 1;
            }
        }
        auto a = ip_frame(6, guest, host, tcp(40010, host, port, iss + 1, next, 0x10));
        put16(a.data() + 34 + 14, 16384);
        put16(a.data() + 34 + 16, 0);
        std::vector<u8> segment(a.begin() + 34, a.end());
        put16(a.data() + 34 + 16, transport_sum(6, guest, host, segment));
        r.send(a.data(), a.size());
    }
    check(lost && fin && received == sent, "a 300 KB transfer through a 16 KB window survives a lost segment");
    close_socket(listener);
}

// The cable out: what the guest sends goes nowhere. In again: a new network, which answers.
void cable_out_and_in() {
    machine_end r;
    check(r.start(), "router starts (cable)");
    const auto discover = ip_frame(17, 0, 0xffffffff, udp(0, 68, 0xffffffff, 67, dhcp_message(1, 0)), 1, 0, false, true);
    // A frame sent right after the cable changes sees the change.
    r.cable->plugged = false;
    r.send(discover.data(), discover.size());
    std::this_thread::sleep_for(std::chrono::milliseconds(60));  // the router looks every 20 ms
    std::vector<u8> f;
    check(!r.receive(f) && r.stats().frames_from_guest == 0, "without the cable nothing answers");
    r.cable->plugged = true;
    r.send(discover.data(), discover.size());
    packet p;
    u8 type;
    u32 address, dns;
    check(next_packet(r, p) && dhcp_reply(p, type, address, dns) && type == 2, "with the cable in again DHCP answers");
}
}  // namespace

int main() {
#ifdef _WIN32
    WSADATA data;
    WSAStartup(MAKEWORD(2, 2), &data);
#endif
    dhcp_arp_icmp_dns();
    dns_setting();
    udp_round_trip();
    tcp_life();
    tcp_bulk();
    cable_out_and_in();
    if (failures) {
        std::printf("net-router-smoke: %d failure(s)\n", failures);
        return 1;
    }
    std::printf("net-router-smoke: ok\n");
    return 0;
}
