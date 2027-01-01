#pragma once

struct backing_state {
    client bound_client{};
    client *machine{};
    mapping_backend backend{};
    void *(*window_reserver)(size_t){};
    u8 *ram{};
    u8 *host_ram{};
    u8 *lfb{};
    u64 ram_bytes{};
    u64 lfb_bytes{};
    u64 lfb_file_offset{};
    i32 ram_fd{-1};
    host_memory::ram_protection protection;
};
static backing_state g_backing;

struct write_log_state {
    std::vector<u8> protected_page;
    std::vector<u64> written;
    // Pages the log asked for from a thread whose edit of the guest's tables would cost every translation
    // (write_log_rearm_later), armed by a CPU's own thread at its next map_pages (arm_wanted: `arming` is its scratch),
    // and the ones armed so since the log last asked (write_log_armed_since).
    std::vector<u64> wanted, arming, in_effect;
    bool wanted_any{};
#if !defined(_WIN32)
    u64 thread{};
    std::unique_ptr<std::atomic<u64>[]> foreign;
    std::atomic<bool> foreign_any{};
#endif
};
static write_log_state g_write_log;
