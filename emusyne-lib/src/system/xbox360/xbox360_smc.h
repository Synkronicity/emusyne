#pragma once
#include <array>
#include <atomic>
#include <cstddef>
#include <deque>
#include <string>

#include "helpers/int.h"

// The System Management Controller's registers behind PCI 1:10.0's BAR0 (CB: 0xEA001000): the
// serial port at +0x10-0x1C, the GPIO registers at +0x20-0x48 and the SMC's message FIFO at
// +0x80-0x94. Messages each way are 16
// bytes, the command in the first (Free60's SMC page). The protocol is libxenon's xenon_smc.c and
// xenon_uart.c, read as documentation. Register values here are the registers' own, little-endian:
// a message's byte n is bits 8n of its word n / 4.
//
// The SMC itself is a separate microcontroller; its answers come from what is documented of them,
// and a command with no documented answer stops the machine.
namespace XBOX360::SMC {

using message = std::array<u8, 16>;

struct core {
    // Serial port: +0x1C its configuration (CB writes 1E6h), kept and reported.
    u32 uart_config{};
    bool uart_configured{};
    std::string uart_line{};

    // GPIO: nine registers at +0x20, +0x24, +0x28, +0x30, +0x34, +0x38, +0x40, +0x44 and +0x48, which
    // libxenon (drivers/xenon_smc/xenon_gpio.c) and the kernel (its helper at 0x80065330) both
    // read-modify-write by index 0-8. libxenon names two: +0x20 the outputs' enables, +0x34 their
    // levels; its Ethernet, sound and Xenos drivers set bits there. The other registers' roles,
    // every reset value and the input pins are not documented: written values are kept, a read
    // before a write reads 0 and is reported, and no pin drives anything.
    static constexpr u32 GPIO_REGISTERS = 9;
    std::array<u32, GPIO_REGISTERS> gpio{};
    std::array<bool, GPIO_REGISTERS> gpio_written{};

    // The clock interrupt: +0x64 its enable (0x10000000 on), +0x6C its status: written 1 it is armed;
    // at the next millisecond the SMC sets it to 3 and raises its line (the PCI bridge's routing slot
    // 0, vector 0x74, PRIO_CLOCK). The kernel arms it at POST 6A and re-arms it in its handler
    // (0x80071260), which counts 10000 x 100 ns a tick: the period, 1 ms. Names and values are the
    // Xenon emulator's (CLCK_INT_ENABLED_REG, CLCK_INT_STATUS_REG; ready 1, taken 3); Linux's port
    // routes PRIO_CLOCK through slot 0 and acknowledges it at 0xEA00106C.
    // +0x68 clears enable bits (inferred from the kernel's stop routine, 0x80064028).
    static constexpr u32 CLOCK_ENABLED = 0x10000000, CLOCK_ARMED = 1, CLOCK_TAKEN = 3;
    u32 clock_enable{}, clock_status{};
    bool clock_enable_written{}, clock_status_written{};
    // `passed` milliseconds went by (more than one where the host ran the machine's timeline late): true where the clock
    // interrupt fires now (armed and enabled). The others, and those that pass while the kernel has not armed it again since
    // the last, are owed: each fires as it does (clock_raise, taken by the writer of the register). The console's kernel
    // arms it well within the millisecond; here several milliseconds may be stepped through at once, or the thread that
    // takes the interrupt be off its host CPU. The kernel keeps its time by counting these interrupts, so one lost put
    // every game's clock a millisecond back for good.
    bool clock_tick(u64 passed = 1);
    static constexpr u64 CLOCK_OWED_MOST = 2000; // a longer stop (the host asleep) is not played back
    u64 clock_owed{}, clock_made_up{}, clock_unarmed{}; // owed now; made up; those of them that passed on a clock not armed
    bool clock_raise{};
    // The real-time clock (command 04h): milliseconds since 2001-11-15 00:00 UTC (Free60's SMC Command
    // 0x04 page; the 4532 kernel, 0x800658C0, adds that epoch in milliseconds from 1601 and scales
    // to 100 ns), counting machine milliseconds from its value at power-on: the host's clock, or
    // XBOX360_RTC (milliseconds since the epoch) for a run that repeats exactly.
    static constexpr u64 RTC_EPOCH_UNIX = 1005782400; // 2001-11-15 00:00:00 UTC
    // The fan algorithm the last 88h chose (no fan is modelled).
    u8 fan_algorithm{};
    u8 audio_mute{}; // byte 1 of the last 8Dh (bit 0: the kernel's argument non-zero)
    u8 power_led[2]{}; // bytes 1 and 2 of the last 8Ch (override and LED off; the boot animation)
    // The video cable the AV pack query (0Fh) reports: the machine's set-up (core::console_options'
    // video output), 0x0C component HD by default; XBOX360_AVPACK (hex) overrides it.
    u8 av_pack{0x0c};
    u8 ir_address{}; // the infrared receiver's, the remote control's channel (16h, 95h)
    // A reboot asked for (82h with byte 1 04): taken by the machine between frames (core::reboot in
    // xbox360.cpp), cleared by the power-on it makes. Written on a CPU thread, read on the frontend's.
    std::atomic<bool> reboot_asked{};
    // The kernel's bug check as its 9Dh message gave it (code, parameters 1 and 2), for 9Fh's stop.
    u32 bug_check[3]{};
    // The ANA, the video chip on the SMC's I2C at 0x70, reached by command 11h (libxenon's
    // xenon_smc_ana_read and _write, documentation only): 32-bit registers by an 8-bit address.
    // Register 0xFE is its ID. The 4532 kernel (0x80109478) packs it as ((v >> 16) & 0xF) << 4 |
    // (v & 0xF), the chip's type: 0x10 bugchecks (0xB4), and every other use compares the type
    // with 0x10 or 0x11. No source gives a Xenon's; its original ANA (no HDMI) is assumed to read
    // below 0x10 (a decision, 2026-12-02), 0x00000001 here, which the kernel treats as any type
    // below 0x10. A Jasper's HANA reads 0x00010001 and a Corona's 0x00020003 (the Xenon emulator's
    // pre-init dumps). Other registers hold what is written; one read before written stops.
    static constexpr u32 ANA_ID = 0x00000001;
    std::array<u32, 256> ana{};
    std::array<bool, 256> ana_written{};
    u64 rtc_power_on_ms{}, elapsed_ms{};

    // The SMI (message) interrupt: +0x5C its enable (bits 0xC on), +0x50 its status (0x10000000
    // pending), +0x58 its acknowledge. A reply first in line while enabled sets the status and raises
    // the SMC's line (routing slot 3, vector 0x14, PRIO_SMM): Linux's routing table and the Xenon
    // emulator's SMC (SMI_INT_*). That an acknowledge clears the status is inferred, and reported.
    static constexpr u32 SMI_ENABLED = 0xc, SMI_PENDING = 0x10000000;
    u32 smi_enable{}, smi_status{}, smi_ack{};
    bool smi_enable_written{};
    // Set where a reply raised the SMI interrupt; the machine routes it and clears this.
    bool smi_raise{};
    // One reply is shown at a time, each with an interrupt of its own: the next one's comes as the one before is done with (+0x94
    // written 0). The 17559 kernel takes one a time (its interrupt, 0x80067DB8, acknowledges and queues a DPC; that, 0x80068C40,
    // reads one message) and has two questions out at once where a 90h meets another thread's: with the second reply's interrupt
    // raised as it was queued, a DPC still queued for the first was the only one, and the second reply stayed here, its thread and
    // those after it waiting for good (Far Cry 3's start: no picture, every processor idle; 2 of 50 starts on a Steam Deck).
    void show_reply();
    u64 replies_behind{}; // those that waited behind another

    // To the SMC: +0x84 bit 2 opens a message, +0x80 takes its words, +0x84 = 0 sends it.
    bool sending{};
    message outgoing{};
    u32 outgoing_words{};
    // From the SMC: +0x94 bit 2 reads set while a reply waits; writing 4 opens it, +0x90 gives its
    // words, writing 0 ends it.
    std::deque<message> replies{};
    bool receiving{};
    u32 reply_words{};

    void reset();
    bool read(u32 offset, u32 &value, char *why, size_t why_size);
    bool write(u32 offset, u32 value, char *why, size_t why_size);

private:
    bool handle(const message &m, char *why, size_t why_size);
    void queue_reply(const message &reply);
};

} // namespace XBOX360::SMC
