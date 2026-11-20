#include "gdbstub.h"
#include "debugger.h"
#include "helpers/sys_interface.h"
#include "helpers/debug.h"

#include <cstdio>
#include <cstring>
#include <cerrno>

#ifdef _WIN32
gdbstub *gdbstub::active = nullptr;
bool gdbstub::init(jsm_system *, debugger_interface *, i32) { printf("\n[gdb] the gdb stub is not available on Windows"); return false; }
void gdbstub::shutdown() {}
void gdbstub::poll() {}
u32 (*gdb_va_translate)(void *ctx, u32 va) = nullptr;
void *gdb_va_translate_ctx = nullptr;
#else
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <fcntl.h>
#include <unistd.h>

gdbstub *gdbstub::active = nullptr;

static i32 hexval(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}
static void put_hex8(std::string &s, u8 v) {
    static const char *h = "0123456789abcdef";
    s.push_back(h[v >> 4]); s.push_back(h[v & 0xF]);
}
static void put_hex32_le(std::string &s, u32 v) {
    for (i32 i = 0; i < 4; i++) put_hex8(s, (v >> (i * 8)) & 0xFF);
}

bool gdbstub::init(jsm_system *s, debugger_interface *d, i32 port) {
    sys = s; dbgr = d;
    dasm = find_dasm();
    if (!dasm || !dasm->gdb_arch) {
        printf("\n[gdb] this core has no gdb support");
        return false;
    }
    listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd < 0) { printf("\n[gdb] socket() failed"); return false; }
    i32 one = 1;
    setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(static_cast<u16>(port));
    if (bind(listen_fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) < 0) { printf("\n[gdb] bind(%d) failed: %s", port, strerror(errno)); close(listen_fd); listen_fd = -1; return false; }
    listen(listen_fd, 1);
    fcntl(listen_fd, F_SETFL, O_NONBLOCK);
    active = this;
    printf("\n[gdb] stub listening on 127.0.0.1:%d (lldb: gdb-remote %d)", port, port);
    return true;
}

void gdbstub::shutdown() {
    if (client_fd >= 0) close(client_fd);
    if (listen_fd >= 0) close(listen_fd);
    client_fd = listen_fd = -1;
    if (active == this) active = nullptr;
}

disassembly_view *gdbstub::find_dasm() {
    if (!dbgr) return nullptr;
    for (auto &v : dbgr->views)
        if (v.kind == dview_disassembly) return &v.disassembly;
    return nullptr;
}

void gdbstub::accept_client() {
    i32 fd = accept(listen_fd, nullptr, nullptr);
    if (fd < 0) return;
    if (client_fd >= 0) close(client_fd);
    client_fd = fd;
    fcntl(client_fd, F_SETFL, O_NONBLOCK);
    i32 one = 1; setsockopt(client_fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    no_ack = false; rx.clear();
    halted = true; ::dbg.do_break = 1;
    printf("\n[gdb] client connected");
}

void gdbstub::poll() {
    if (listen_fd < 0) return;
    if (client_fd < 0) { accept_client(); if (client_fd < 0) return; }
    if (!halted && ::dbg.do_break) { halted = true; send_packet("S05"); }
    char buf[2048];
    ssize_t n = recv(client_fd, buf, sizeof(buf), 0);
    if (n == 0) { printf("\n[gdb] client disconnected"); close(client_fd); client_fd = -1; halted = false; return; }
    if (n < 0) return;
    on_bytes(buf, static_cast<i32>(n));
}

void gdbstub::send_raw(const char *p, size_t n) {
    if (client_fd < 0) return;
    size_t off = 0;
    while (off < n) {
        ssize_t w = ::send(client_fd, p + off, n - off, 0);
        if (w <= 0) { if (errno == EAGAIN) continue; break; }
        off += static_cast<size_t>(w);
    }
}

void gdbstub::send_packet(const std::string &payload) {
    std::string out = "$";
    u8 cksum = 0;
    for (char c : payload) { out.push_back(c); cksum += static_cast<u8>(c); }
    out.push_back('#');
    put_hex8(out, cksum);
    send_raw(out.data(), out.size());
}

void gdbstub::on_bytes(const char *data, i32 len) {
    for (i32 i = 0; i < len; i++) {
        char c = data[i];
        if (c == '\x03') { halt("interrupt"); send_packet("S02"); continue; }
        if (c == '+' || c == '-') continue;
        rx.push_back(c);
    }
    for (;;) {
        size_t dollar = rx.find('$');
        if (dollar == std::string::npos) { rx.clear(); break; }
        size_t hash = rx.find('#', dollar);
        if (hash == std::string::npos || hash + 2 >= rx.size()) { if (dollar) rx.erase(0, dollar); break; }
        std::string pkt = rx.substr(dollar + 1, hash - dollar - 1);
        rx.erase(0, hash + 3);
        if (!no_ack) send_raw("+", 1);
        handle_packet(pkt);
    }
}

u32 (*gdb_va_translate)(void *ctx, u32 va) = nullptr;
void *gdb_va_translate_ctx = nullptr;

bool gdbstub::read_mem(u32 addr, u32 len, std::string &hex_out) {
    if (!dbgr) return false;
    u8 row[16];
    for (u32 done = 0; done < len;) {
        u32 a = addr + done;
        u32 base_va = a & ~0xFu;
        u32 base = base_va;
        if (gdb_va_translate && gdb_va_translate_ctx) {
            u32 pa = gdb_va_translate(gdb_va_translate_ctx, base_va);
            if (pa) base = pa;
        }
        base &= 0x1FFFFFFF;
        bool got = false;
        for (auto &v : dbgr->views) {
            if (v.kind != dview_memory) continue;
            memory_view &mv = v.memory;
            for (auto &m : mv.modules) {
                if (base < m.addr_start || base > m.addr_end || !m.read_mem16) continue;
                m.read_mem16(m.read_mem16_ptr, base, row);
                got = true; break;
            }
            if (got) break;
        }
        if (!got) return false;
        u32 off = a - base_va;
        while (off < 16 && done < len) { put_hex8(hex_out, row[off]); off++; done++; }
    }
    return true;
}

void gdbstub::halt(const char *) {
    halted = true;
    ::dbg.do_break = 1;
}

u32 gdbstub::current_pc() {
    if (dasm && dasm->get_disassembly_vars.func)
        return dasm->get_disassembly_vars.func(dasm->get_disassembly_vars.ptr, *dasm).address_of_executing_instruction;
    return 0;
}

void gdbstub::resume(bool step) {
    if (dasm) {
        u32 pc = current_pc();
        if (dasm->breakpoints.exact.count(pc)) dasm->breakpoints.request_skip(pc);
        if (step) dasm->breakpoints.request_step();
    }
    halted = false;
    ::dbg.do_break = 0;
}

static u32 reg_byte_size(const cpu_reg_context &r) {
    switch (r.kind) {
        case RK_int16: return 2;
        case RK_int8: case RK_int4: case RK_bool: case RK_bitflags: return 1;
        case RK_double: return 8;
        default: return 4;
    }
}
static void append_reg_hex(std::string &s, const cpu_reg_context &r) {
    if (r.kind == RK_double) {
        u64 bits; memcpy(&bits, &r.double_data, 8);
        for (i32 i = 0; i < 8; i++) put_hex8(s, static_cast<u8>((bits >> (i * 8)) & 0xFF));
    } else {
        u32 sz = reg_byte_size(r), v = r.int32_data;
        for (u32 i = 0; i < sz; i++) put_hex8(s, static_cast<u8>((v >> (i * 8)) & 0xFF));
    }
}

void gdbstub::refresh_regs() {
    if (dasm && dasm->fill_view.func) dasm->fill_view.func(dasm->fill_view.ptr, *dasm);
}

void gdbstub::read_all_regs(std::string &hex_out) {
    refresh_regs();
    if (!dasm) return;
    for (auto &r : dasm->cpu.regs) append_reg_hex(hex_out, r);
}

bool gdbstub::read_one_reg(u32 n, std::string &hex_out) {
    if (!dasm || n >= dasm->cpu.regs.size()) return false;
    refresh_regs();
    append_reg_hex(hex_out, dasm->cpu.regs[n]);
    return true;
}

const std::string &gdbstub::target_xml() {
    if (!xml_cache.empty() || !dasm) return xml_cache;
    std::string x = "<?xml version=\"1.0\"?>\n<!DOCTYPE target SYSTEM \"gdb-target.dtd\">\n<target version=\"1.0\">\n";
    x += "  <architecture>" + std::string(dasm->gdb_arch) + "</architecture>\n";
    x += "  <feature name=\"" + std::string(dasm->gdb_feature) + "\">\n";
    char line[200], nm[24];
    for (auto &r : dasm->cpu.regs) {
        u32 j = 0;
        for (; r.name[j] && j < static_cast<u32>(sizeof(nm)) - 1; j++) { char c = r.name[j]; nm[j] = (c >= 'A' && c <= 'Z') ? c + 32 : c; }
        nm[j] = 0;
        const char *extra = "";
        if (strcmp(nm, "pc") == 0) extra = " type=\"code_ptr\"";
        else if (strcmp(nm, "r15") == 0) extra = " type=\"data_ptr\"";
        snprintf(line, sizeof(line), "    <reg name=\"%s\" bitsize=\"%u\" regnum=\"%u\"%s/>\n",
                 nm, reg_byte_size(r) * 8, r.index, extra);
        x += line;
    }
    x += "  </feature>\n</target>\n";
    xml_cache = x;
    return xml_cache;
}

void gdbstub::handle_packet(const std::string &pkt) {
    if (pkt.empty()) { send_packet(""); return; }
    char cmd = pkt[0];
    switch (cmd) {
        case 'q':
            if (pkt.rfind("qSupported", 0) == 0) { send_packet("PacketSize=4000;QStartNoAckMode+;qXfer:features:read+"); return; }
            if (pkt == "qAttached") { send_packet("1"); return; }
            if (pkt == "qC") { send_packet("QC1"); return; }
            if (pkt.rfind("qfThreadInfo", 0) == 0) { send_packet("m1"); return; }
            if (pkt.rfind("qsThreadInfo", 0) == 0) { send_packet("l"); return; }
            if (pkt.rfind("qXfer:features:read:", 0) == 0) {
                size_t colon = pkt.rfind(':');
                size_t comma = pkt.find(',', colon);
                u32 off = static_cast<u32>(strtoul(pkt.substr(colon + 1, comma - colon - 1).c_str(), nullptr, 16));
                u32 ln = static_cast<u32>(strtoul(pkt.substr(comma + 1).c_str(), nullptr, 16));
                const std::string &xml = target_xml();
                if (off >= xml.size()) { send_packet("l"); return; }
                u32 end = off + ln; if (end > xml.size()) end = xml.size();
                std::string body = (end < xml.size() ? "m" : "l") + xml.substr(off, end - off);
                send_packet(body); return;
            }
            send_packet(""); return;
        case 'Q':
            if (pkt == "QStartNoAckMode") { no_ack = true; send_packet("OK"); return; }
            send_packet(""); return;
        case 'H': send_packet("OK"); return;
        case '?': send_packet("S05"); return;
        case 'm': {
            size_t comma = pkt.find(',');
            if (comma == std::string::npos) { send_packet("E01"); return; }
            u32 addr = static_cast<u32>(strtoul(pkt.substr(1, comma - 1).c_str(), nullptr, 16));
            u32 len = static_cast<u32>(strtoul(pkt.substr(comma + 1).c_str(), nullptr, 16));
            std::string out;
            if (read_mem(addr, len, out)) send_packet(out); else send_packet("E03");
            return;
        }
        case 'g': {
            std::string out; read_all_regs(out);
            if (out.empty()) send_packet("E01"); else send_packet(out);
            return;
        }
        case 'p': {
            u32 n = static_cast<u32>(strtoul(pkt.c_str() + 1, nullptr, 16));
            std::string out;
            if (read_one_reg(n, out)) send_packet(out); else send_packet("E01");
            return;
        }
        case 'Z': case 'z': {
            if (pkt.size() < 4 || (pkt[1] != '0' && pkt[1] != '1')) { send_packet(""); return; }
            size_t c1 = pkt.find(',');
            if (c1 == std::string::npos) { send_packet("E01"); return; }
            size_t c2 = pkt.find(',', c1 + 1);
            size_t alen = (c2 == std::string::npos ? pkt.size() : c2) - c1 - 1;
            u32 addr = static_cast<u32>(strtoul(pkt.substr(c1 + 1, alen).c_str(), nullptr, 16));
            if (dasm) { if (cmd == 'Z') dasm->breakpoints.add(addr); else dasm->breakpoints.remove(addr); }
            send_packet("OK"); return;
        }
        case 'c': case 'C': resume(false); return;
        case 's': case 'S': resume(true); return;
        case 'v':
            if (pkt.rfind("vCont?", 0) == 0) { send_packet("vCont;c;C;s;S"); return; }
            if (pkt.rfind("vCont", 0) == 0) {
                bool step = pkt.find(";s") != std::string::npos || pkt.find(";S") != std::string::npos;
                resume(step); return;
            }
            send_packet(""); return;
        case 'D': resume(false); send_packet("OK"); return;
        case 'k': send_packet("OK"); return;
        default: send_packet(""); return;
    }
}
#endif

void gdb_va_translate_release(void *ctx)
{
    if (gdb_va_translate_ctx != ctx) return;
    gdb_va_translate = nullptr;
    gdb_va_translate_ctx = nullptr;
}
