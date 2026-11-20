#pragma once

#include "helpers/int.h"
#include <string>

struct jsm_system;
struct debugger_interface;
struct disassembly_view;

extern u32 (*gdb_va_translate)(void *ctx, u32 va);
extern void *gdb_va_translate_ctx;
void gdb_va_translate_release(void *ctx);

struct gdbstub {
    bool init(jsm_system *sys, debugger_interface *dbgr, i32 port);
    void shutdown();
    void poll();
    bool is_halted() const { return halted; }
    bool enabled() const { return listen_fd >= 0; }

    static gdbstub *active;

private:
    jsm_system *sys{};
    debugger_interface *dbgr{};
    disassembly_view *dasm{};
    i32 listen_fd{-1};
    i32 client_fd{-1};
    bool halted{false};
    bool no_ack{false};
    std::string rx;

    void accept_client();
    void on_bytes(const char *data, i32 len);
    void handle_packet(const std::string &pkt);
    void send_packet(const std::string &payload);
    void send_raw(const char *p, size_t n);

    disassembly_view *find_dasm();
    bool read_mem(u32 addr, u32 len, std::string &hex_out);
    void refresh_regs();
    void read_all_regs(std::string &hex_out);
    bool read_one_reg(u32 n, std::string &hex_out);
    const std::string &target_xml();
    u32 current_pc();
    void resume(bool step);
    void halt(const char *reason);

    std::string xml_cache;
};
