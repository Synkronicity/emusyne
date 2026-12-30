#pragma once
#include <array>
#include <cstddef>
#include <utility>
#include <vector>
#include "helpers/int.h"
#include "component/cpu/x86/x86.h"
#include "xbox_boot_diag.h"

namespace XBOX {
struct core;

enum class access_kind : u8 { memory_read, memory_write, io_read, io_write, device_transfer, smc_boot, cpu_config, pm_event, dsp_execution, voice_execution };
// Those the machine goes on from (core::fail).
constexpr bool refused(access_kind kind) {
    return kind != access_kind::smc_boot && kind != access_kind::cpu_config && kind != access_kind::dsp_execution;
}
struct stop_record {
    bool valid{};
    access_kind kind{};
    u32 address{}, value{}, eip{}, cr0{}, cr3{}, cr4{};
    u16 cs{};
    u8 width{};
};
#if XBOX_BOOT_DIAG
enum class event_kind : u8 { reset, io_read, io_write, post, serial, unsupported, checkpoint, fault };
struct boot_event {
    u64 cycle{}, repeats{1};
    u32 eip{}, address{}, value{};
    u16 cs{};
    u8 width{};
    event_kind kind{};
};
struct boot_capture {
    static constexpr size_t capacity = 2048;
    std::array<boot_event, capacity> events{};
    size_t size{};
    u64 dropped{};
    std::array<u8, 16384> serial{};
    size_t serial_size{};
    u64 serial_dropped{};
    const boot_event &at(size_t index) const { return events[(dropped + index) % capacity]; }
    void append(boot_event event);
    void transmit(u8 byte);
};
#endif

struct DIAGNOSTICS {
    explicit DIAGNOSTICS(core *parent) : bus(parent) {}
#if XBOX_BOOT_DIAG
    void get_watch_record(u32 value, u32 eip) {
        if (get_watch_count < 64) get_watch[get_watch_count++] = {value, eip};
    }

    void access_trace(u32 address, u32 value, u8 width, bool write, u32 eip) {
        recent_access[recent_access_count++ & 255] = {address, value, eip, width, write};
        if (address >= 0x03fb3000 && address < 0x03fb3040 && wait_watch_count < 64) {
            wait_watch[wait_watch_count++] = {value, eip, 0};
        }
        if ((address == 0xfd0032a4 || address == 0xfd800044) && !write && get_watch_count < 64) {
            get_watch[get_watch_count++] = {value, eip};
        }
    }

    void count_irq(u8 line) {
        if (line == 3) ++irq3_count;
        if (line == 6) ++irq6_count;
    }
    void record(event_kind kind, u32 address = 0, u32 value = 0, u8 width = 0);
    void checkpoint(u32 id);
#else
    void get_watch_record(u32, u32) {}
    void access_trace(u32, u32, u8, bool, u32) {}
    void count_irq(u8) {}
#endif
    void watch_kernel_launches();
    void resolve_kernel_watch();
    void report_display_mode();
    void report_launch(u32 launch);
    [[nodiscard]] u32 ram_dword(u32 at) const;
    [[nodiscard]] u32 kernel_variable(u32 at) const;
    void say_guest_exceptions(bool kernel_restarted);
    void report_refused(const stop_record &record) const;
    void report_stop(const stop_record &record) const;
    void watch_stuck_guest();
    void report_stuck_guest();
#if defined(XBOX_DIAG)
    void start_eip_census();
    void report_eip_census() const;
    struct gpu_access_timer {
        u64 &ticks;
        u64 (*const counter)();
        const u64 began;
        gpu_access_timer(DIAGNOSTICS &diagnostics, u64 (*read)()) : ticks(diagnostics.gpu_access_ticks), counter(read), began(read ? read() : 0) {}
        ~gpu_access_timer() { if (began) ticks += counter() - began; }
    };
#else
    void start_eip_census() {}
    void report_eip_census() const {}
    struct gpu_access_timer {
        gpu_access_timer(DIAGNOSTICS &, u64 (*)()) {}
    };
#endif

    core *bus;
#if XBOX_BOOT_DIAG
    // What the boot's wait loops poll: the notifier at 3FB3000h, PFIFO GET at FD0032A4h
    // and FD800044h.
    struct { u32 address{}, value{}, eip{}; u8 width{}; bool write{}; } recent_access[256];
    u32 recent_access_count{};
    struct { u32 value{}, eip{}; u64 cycle{}; } wait_watch[64];
    u32 wait_watch_count{};
    struct { u32 value{}, eip{}; } get_watch[64];
    u32 get_watch_count{};
    u32 irq3_count{}, irq6_count{};
    boot_capture capture;
    struct gpu_write_sample { u32 offset{}, value{}, get{}, put{}, state{}; };
    std::array<gpu_write_sample, 128> gpu_writes{};
    u32 gpu_write_count{};
    struct { u32 instance{}, object{}, limit{}, frame{}, address{}, get{}, put{}, word{}; bool valid{}; } gpu_command_fault;
    struct dsp_dma_statistics {
        std::array<std::array<u64, 16>, 2> words{};
        std::array<std::array<u64, 16>, 2> nonzero{};
    };
    std::array<dsp_dma_statistics, 2> dsp_dma_stats{};
#endif
    // XLaunchNewImage leaves its LAUNCH_DATA_PAGE at LaunchDataPage, ordinal 164, and quick-reboots
    // through HalReturnToFirmware, ordinal 49, and the kernel it restarts counts KeTickCount,
    // ordinal 156, up from zero again.
    struct kernel_watch_state {
        bool resolved{};
        u32 tick_at{}, launch_at{};
        u32 last_tick{}, last_launch{};
        // The restarted kernel copies the page to its own within frames.
        u64 said{}, said_frame{};
        u64 mode_said{};
    } kernel_watch;
    // #NM, the kernel's lazy x87 switch.
    struct guest_exception_note { u64 frame{}; u32 eip{}, cr2{}; i32 err{}; u8 vector{}; };
    struct {
        std::array<guest_exception_note, 16> notes{};
        u32 count{}, said{}, lazy_x87{};
    } guest_exceptions;
    static constexpr u32 idle_report_frames = 300;
    struct stuck_watch_state {
        u64 cpu{}, idle{};
        u32 idle_frames{};
        bool reported{};
    } stuck_watch;
#if defined(XBOX_DIAG)
    struct eip_census_t {
        bool enabled{};
        u64 from_frame{};
        std::vector<std::pair<u32, u64>> table;
        bool started{};
        X86::core<X86::v80686_p3>::native_debug_counts start{};
        u64 start_ns{};
        void note(u32 eip) {
            const size_t mask = table.size() - 1;
            for (size_t i = 0, h = (static_cast<u64>(eip) * 0x9e3779b97f4a7c15ull) >> 48; i <= mask; ++i) {
                auto &entry = table[(h + i) & mask];
                if (!entry.second) {
                    entry.first = eip;
                    entry.second = 1;
                    return;
                }
                if (entry.first == eip) {
                    ++entry.second;
                    return;
                }
            }
        }
    } eip_census;
    u64 gpu_access_ticks{};
#endif
};
}
