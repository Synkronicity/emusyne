#include <cstdio>

#include "helpers/report_unmodelled.h"
#include "xbox360_smc.h"

namespace XBOX360::SMC {
namespace {

void print_message(const char *direction, const message &m) {
    std::fprintf(stderr, "[xbox360] SMC %s", direction);
    for (u8 b : m) std::fprintf(stderr, " %02x", b);
    std::fprintf(stderr, "\n");
}

} // namespace

void core::reset() {
    uart_config = 0;
    uart_configured = false;
    uart_line.clear();
    sending = receiving = false;
    outgoing = {};
    outgoing_words = reply_words = 0;
    replies.clear();
    gpio = {};
    gpio_written = {};
}

namespace {
constexpr u32 gpio_offsets[core::GPIO_REGISTERS] = {0x20, 0x24, 0x28, 0x30, 0x34, 0x38, 0x40, 0x44, 0x48};
constexpr const char *gpio_read_reports[core::GPIO_REGISTERS] = {
    "GPIO output enables (+0x20) read before written: reads 0 (reset value not documented)",
    "GPIO register +0x24 (role not documented) read before written: reads 0",
    "GPIO register +0x28 (role not documented) read before written: reads 0",
    "GPIO register +0x30 (role not documented) read before written: reads 0",
    "GPIO output levels (+0x34) read before written: reads 0 (reset value not documented)",
    "GPIO register +0x38 (role not documented) read before written: reads 0",
    "GPIO register +0x40 (role not documented) read before written: reads 0",
    "GPIO register +0x44 (role not documented) read before written: reads 0",
    "GPIO register +0x48 (role not documented) read before written: reads 0",
};
constexpr const char *gpio_write_reports[core::GPIO_REGISTERS] = {
    "GPIO output enables (+0x20) written: kept, no pin modelled",
    "GPIO register +0x24 written: kept, its role not documented",
    "GPIO register +0x28 written: kept, its role not documented",
    "GPIO register +0x30 written: kept, its role not documented",
    "GPIO output levels (+0x34) written: kept, no pin modelled",
    "GPIO register +0x38 written: kept, its role not documented",
    "GPIO register +0x40 written: kept, its role not documented",
    "GPIO register +0x44 written: kept, its role not documented",
    "GPIO register +0x48 written: kept, its role not documented",
};
int gpio_index(u32 offset) {
    for (u32 i = 0; i < core::GPIO_REGISTERS; ++i)
        if (gpio_offsets[i] == offset) return static_cast<int>(i);
    return -1;
}
} // namespace

// The SMC's answers. Only commands with a documented reply are here.
bool core::handle(const message &m, char *why, size_t why_size) {
    print_message("<-", m);
    switch (m[0]) {
        case 0x01: {
            // "Query power on type" (Free60's SMC Command 0x01 page): reply 01 WW 00 XX YY ZZ, WW the
            // event that powered the console up, 0x11 for the power button, which is how this one
            // starts (the chassis' Power control). XX, YY and ZZ are "??" there; Free60's example
            // reply has them 0, and so does this one.
            report_unmodelled("xbox360 SMC", "power-on type (01h): the power button; its bytes 3-5 (meaning unknown) 0, as Free60's example");
            message reply{0x01, 0x11};
            print_message("->", reply);
            replies.push_back(reply);
            return true;
        }
        case 0x12: {
            // "Request SMC version". Free60's SMC page gives one example reply, 12 41 02 03 00 00,
            // without saying what its bytes mean or which board it came from; this is that reply.
            report_unmodelled("xbox360 SMC", "version query (12h): Free60's example reply 12 41 02 03, unverified");
            message reply{0x12, 0x41, 0x02, 0x03};
            print_message("->", reply);
            replies.push_back(reply);
            return true;
        }
        default:
            std::snprintf(why, why_size, "SMC command %02xh: no documented reply is modelled", m[0]);
            return false;
    }
}

bool core::read(u32 offset, u32 &value, char *why, size_t why_size) {
    switch (offset) {
        // Serial status: bit 1 ready to send (always), bit 0 a byte received (never).
        case 0x18: value = 2; return true;
        case 0x1c:
            if (!uart_configured) break;
            report_unmodelled("xbox360 SMC", "serial configuration (+0x1C) read back as last written");
            value = uart_config;
            return true;
        // Ready for a message at any time.
        case 0x84: value = 4; return true;
        case 0x90:
            if (!receiving || replies.empty() || reply_words >= 4) {
                std::snprintf(why, why_size, "SMC +0x90: a reply word read with no reply open (word %u)", reply_words);
                return false;
            }
            {
                const message &r = replies.front();
                const u32 at = 4 * reply_words++;
                value = r[at] | (r[at + 1] << 8) | (r[at + 2] << 16) | (static_cast<u32>(r[at + 3]) << 24);
            }
            return true;
        case 0x94: value = replies.empty() ? 0 : 4; return true;
        default:
            if (const int g = gpio_index(offset); g >= 0) {
                if (!gpio_written[g]) report_unmodelled("xbox360 SMC", gpio_read_reports[g]);
                value = gpio[g];
                return true;
            }
            break;
    }
    std::snprintf(why, why_size, "PCI SMC BAR0 +0x%x: read not modelled", offset);
    return false;
}

bool core::write(u32 offset, u32 value, char *why, size_t why_size) {
    if (const int g = gpio_index(offset); g >= 0) {
        report_unmodelled("xbox360 SMC", gpio_write_reports[g], value);
        gpio[g] = value;
        gpio_written[g] = true;
        return true;
    }
    switch (offset) {
        case 0x14: {
            const char c = static_cast<char>(value & 0xff);
            if (c == '\n') {
                std::fprintf(stderr, "[xbox360 serial] %s\n", uart_line.c_str());
                uart_line.clear();
            } else if (c != '\r') {
                uart_line += c;
            }
            return true;
        }
        case 0x1c:
            report_unmodelled("xbox360 SMC", "serial configuration (+0x1C) written: kept, no effect modelled", value);
            uart_config = value;
            uart_configured = true;
            return true;
        case 0x80:
            if (!sending || outgoing_words >= 4) {
                std::snprintf(why, why_size, "SMC +0x80: a message word (%08x) with no message open (word %u)", value,
                              outgoing_words);
                return false;
            }
            for (u32 i = 0; i < 4; ++i) outgoing[4 * outgoing_words + i] = static_cast<u8>(value >> (8 * i));
            ++outgoing_words;
            return true;
        case 0x84:
            if (value == 4) {
                sending = true;
                outgoing = {};
                outgoing_words = 0;
                return true;
            }
            if (value == 0 && sending) {
                sending = false;
                // CB sends one word and leaves the rest zero.
                return handle(outgoing, why, why_size);
            }
            break;
        case 0x94:
            if (value == 4 && !replies.empty()) {
                receiving = true;
                reply_words = 0;
                return true;
            }
            if (value == 0 && receiving) {
                // A reply is done with when it is closed, read in full or not.
                receiving = false;
                replies.pop_front();
                return true;
            }
            break;
        default: break;
    }
    std::snprintf(why, why_size, "PCI SMC BAR0 +0x%x: write of %08x not modelled", offset, value);
    return false;
}

} // namespace XBOX360::SMC
