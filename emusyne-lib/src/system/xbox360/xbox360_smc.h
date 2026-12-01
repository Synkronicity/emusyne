#pragma once
#include <array>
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
};

} // namespace XBOX360::SMC
