#pragma once
#include <array>
#include <cstddef>
#include <deque>
#include <string>

#include "helpers/int.h"

// The System Management Controller's registers behind PCI 1:10.0's BAR0 (CB: 0xEA001000): the
// serial port at +0x10-0x1C and the SMC's message FIFO at +0x80-0x94. Messages each way are 16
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
