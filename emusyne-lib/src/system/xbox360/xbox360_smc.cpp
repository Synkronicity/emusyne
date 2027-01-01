#include <chrono>
#include <cstdio>
#include <cstdlib>

#include "helpers/report_unmodelled.h"
#include "helpers/test_env.h"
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
    fan_algorithm = 0;
    audio_mute = 0;
    power_led[0] = power_led[1] = 0;
    reboot_asked.store(false, std::memory_order_relaxed);
    ana.fill(0);
    ana_written.fill(false);
    uart_line.clear();
    sending = receiving = false;
    outgoing = {};
    outgoing_words = reply_words = 0;
    replies.clear();
    replies_behind = 0;
    gpio = {};
    gpio_written = {};
    clock_enable = clock_status = 0;
    clock_owed = 0;
    clock_raise = false;
    smi_enable = smi_status = smi_ack = 0;
    smi_enable_written = smi_raise = false;
    clock_enable_written = clock_status_written = false;
    elapsed_ms = 0;
    if (const char *env = test_env("XBOX360_RTC")) {
        rtc_power_on_ms = std::strtoull(env, nullptr, 10);
    } else {
        const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        rtc_power_on_ms = static_cast<u64>(now) - RTC_EPOCH_UNIX * 1000;
    }
}

void core::queue_reply(const message &reply) {
    replies.push_back(reply);
    if (replies.size() == 1) show_reply();
    else ++replies_behind;
}

void core::show_reply() {
    if (smi_enable & SMI_ENABLED) {
        smi_status = SMI_PENDING;
        smi_raise = true;
    }
}

bool core::clock_tick(u64 passed) {
    elapsed_ms += passed;
    if (clock_enable != CLOCK_ENABLED) {
        clock_owed = 0;
        return false;
    }
    const bool fires = clock_status == CLOCK_ARMED;
    if (fires || clock_status == CLOCK_TAKEN) clock_owed = std::min(clock_owed + passed - fires, CLOCK_OWED_MOST);
    if (!fires) {
        clock_unarmed += passed;
        return false;
    }
    clock_status = CLOCK_TAKEN;
    return true;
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
            queue_reply(reply);
            return true;
        }
        case 0x12: {
            // "Request SMC version". Free60's SMC page gives one example reply, 12 41 02 03 00 00,
            // without saying what its bytes mean or which board it came from; this is that reply.
            report_unmodelled("xbox360 SMC", "version query (12h): Free60's example reply 12 41 02 03, unverified");
            message reply{0x12, 0x41, 0x02, 0x03};
            print_message("->", reply);
            queue_reply(reply);
            return true;
        }
        case 0x04: {
            // The real-time clock: 04, its milliseconds in bytes 1-5 (least significant first, wrapping
            // at 2^40), byte 6 bit 0 set where the time is set (the kernel's 0x800658C0 reads these and
            // returns 0x40050001 without bit 0). The time is set here, as on a console whose owner
            // set it. Free60's page draws six time bytes, but the kernel reads five.
            const u64 ms = (rtc_power_on_ms + elapsed_ms) & ((u64{1} << 40) - 1);
            message reply{0x04};
            for (int i = 0; i < 5; ++i) reply[1 + i] = static_cast<u8>(ms >> (8 * i));
            reply[6] = 1;
            print_message("->", reply);
            queue_reply(reply);
            return true;
        }
        case 0x0f: {
            // The AV pack: which video cable is plugged in, its code in byte 1 (libxenon's
            // xenon_smc_read_avpack, documentation only). Its xenos.c names the codes: 0x57 the
            // normal composite cable, 0x47 SCART, 0x54 composite and S-video, 0x0F/0x0C
            // component, 0x5B/0x59 VGA, 0x1E/0x1F HDMI (no HDMI port on a Xenon board). The 4532
            // kernel (0x80107868) takes bits 2-4 as the pack's type, bits 0-1 and bit 6 apart. The
            // cable is the machine's set-up, not a value to find: the video output option's
            // (av_pack: component HD by default), unless XBOX360_AVPACK (hex) names another.
            u8 pack = av_pack;
            if (const char *env = test_env("XBOX360_AVPACK")) pack = static_cast<u8>(std::strtoul(env, nullptr, 16));
            report_unmodelled("xbox360 SMC", "AV pack (0Fh): the cable is a set-up choice (the video output option, XBOX360_AVPACK)", pack);
            message reply{0x0f, pack};
            print_message("->", reply);
            queue_reply(reply);
            return true;
        }
        case 0x07: {
            // "query temperature sensors" (the Xenon emulator's SMC_QUERY_TEMP_SENS): four readings,
            // CPU, GPU, eDRAM and chassis (its order), each 8.8 fixed point in degrees, little-endian as
            // libxenon's xenon_smc_query_sensors reads them (buf[1] | buf[2] << 8, over 256). The
            // readings are the Xenon emulator's, from Free60's wiki, which it logs as 241Bh, 2FA4h,
            // 2C24h, 262Ch: about 36, 48, 44 and 38 degrees (owner's decision, 2026-12-02). No
            // sensor is modelled: they never change.
            static constexpr u16 readings[4] = {0x241b, 0x2fa4, 0x2c24, 0x262c};
            message reply{0x07};
            for (u32 i = 0; i < 4; ++i) {
                reply[1 + 2 * i] = static_cast<u8>(readings[i]);
                reply[2 + 2 * i] = static_cast<u8>(readings[i] >> 8);
            }
            report_unmodelled("xbox360 SMC", "temperatures (07h): fixed readings, the Xenon emulator's (about 36, 48, 44, 38 degrees)");
            print_message("->", reply);
            queue_reply(reply);
            return true;
        }
        case 0x0a: {
            // "request tray state" (Free60's SMC page; its example reply 0A 60). The Xenon
            // emulator (documentation only) names the states: 60h open, 61h open requested, 62h
            // closed, 63h opening, 64h closing, 65h unknown, 66h spinning up. The DVD drive's tray
            // is not modelled: always shut, a disc in it or not.
            message reply{0x0a, 0x62};
            report_unmodelled("xbox360 SMC", "tray state (0Ah): closed, no tray modelled (the Xenon emulator's state names)", 0x62);
            print_message("->", reply);
            queue_reply(reply);
            return true;
        }
        case 0x11: {
            // The SMC's I2C. Only the ANA (address 0x70, sent as 0xF0) is modelled, as libxenon
            // reaches it: 10h reads register byte 6 (byte 2 the count, 5, and byte 5 0xF0 again),
            // replying with byte 1 the error (0) and bytes 4-7 the register, least significant
            // first; 60h writes bytes 8-11 to register byte 6, replying byte 1 0. The reply's other
            // bytes have no source: 0.
            const u8 reg = m[6];
            if (m[3] != 0xf0 || (m[1] != 0x10 && m[1] != 0x60) || (m[1] == 0x10 && (m[2] != 5 || m[5] != 0xf0))) {
                std::snprintf(why, why_size, "SMC 11h (I2C) %02x %02x %02x %02x %02x: only the ANA's reads (10h) and "
                                             "writes (60h), as libxenon makes them, are modelled",
                              m[1], m[2], m[3], m[4], m[5]);
                return false;
            }
            message reply{0x11, 0};
            if (m[1] == 0x10) {
                u32 v = 0;
                if (reg == 0xfe) {
                    report_unmodelled("xbox360 SMC", "ANA ID (register FEh): assumed 00000001, a type below 10h (no source for a Xenon)");
                    v = ANA_ID;
                } else if (!ana_written[reg] && (reg == 0xfc || reg == 0xfd || reg == 0x00)) {
                    // Both pre-init dumps (a Jasper's HANA, a Corona's: the Xenon emulator's
                    // HANA_State.h) read 0 here. The kernel (0x80109494) sets a flag where FCh or
                    // FDh is not 0; 1888's mode set reads register 0 before it writes it.
                    report_unmodelled("xbox360 SMC", "ANA register 00h/FCh/FDh read before written: 0, as both HANA dumps (unchecked on an ANA)", reg);
                    v = 0;
                } else if (!ana_written[reg] && reg == 0xd9) {
                    // The 17559 kernel only reads it to set or clear bit 18 and write it back
                    // (0x800C04E0, 0x800C07C0, 0x800C0FE8). Its other bits' power-on value has no
                    // source for an ANA (a Corona's HANA dump has 0, a Jasper's 20h): 0.
                    report_unmodelled("xbox360 SMC", "ANA register D9h read before written, to set or clear bit 18: 0 (no source)", reg);
                    v = 0;
                } else if (ana_written[reg]) {
                    v = ana[reg];
                } else {
                    std::snprintf(why, why_size, "SMC 11h: ANA register %02xh read before written: its power-on value has no source", reg);
                    return false;
                }
                for (int i = 0; i < 4; ++i) reply[4 + i] = static_cast<u8>(v >> (8 * i));
            } else {
                const u32 v = m[8] | (m[9] << 8) | (m[10] << 16) | (static_cast<u32>(m[11]) << 24);
                report_unmodelled("xbox360 SMC", "ANA register written: kept, no video output modelled (register)", reg);
                ana[reg] = v;
                ana_written[reg] = true;
            }
            report_unmodelled("xbox360 SMC", "I2C reply (11h): bytes 2-3 (and 4-15 after a write) 0, no source");
            print_message("->", reply);
            queue_reply(reply);
            return true;
        }
        case 0x88:
            // Set the fan algorithm: byte 1 (libxenon's xenon_smc_set_fan_algorithm, documentation
            // only), sent with no reply asked for (libxenon reads none; the 4532 kernel's two
            // senders, 0x8006B630 and 0x8006B9E0, pass no reply buffer to 0x800647A8). The 4532
            // kernel sets bit 0 or leaves it clear. No fan is modelled: kept, and no reply.
            fan_algorithm = m[1];
            report_unmodelled("xbox360 SMC", "fan algorithm (88h): kept, no fan modelled", m[1]);
            return true;
        case 0x8c:
            // "set power LED" (the Xenon emulator's command names; libxenon's xenon_smc_set_power_led
            // and xenon_smc_start_bootanim, documentation only): byte 1 bit 0 an override, bit 1 the
            // LED off; byte 2 starts the ring of light's boot animation. 1888's bootanim sends
            // 8C 01 01. No reply; no LED is modelled: kept.
            power_led[0] = m[1];
            power_led[1] = m[2];
            report_unmodelled("xbox360 SMC", "power LED (8Ch): kept, no LED modelled (byte 1 << 8 | byte 2)",
                              static_cast<u32>(m[1]) << 8 | m[2]);
            return true;
        case 0x8d:
            // "set audio mute" (Free60's SMC page: two bytes, its example 8D 01). The 4532 kernel's
            // sender (0x800657F0) puts bit 0 of byte 1 for its argument being non-zero, waits until
            // 100 ms after its last send, and passes no reply buffer to 0x800647A8; its audio
            // set-up (0x800F03D0) sends 1. No audio output is modelled: kept, and no reply.
            audio_mute = m[1];
            report_unmodelled("xbox360 SMC", "audio mute (8Dh): kept, no audio output modelled", m[1]);
            return true;
        case 0x82:
            // Power (libxenon's xenon_smc_power_reboot sends 82 04 30 00 and xenon_smc_power_shutdown
            // 82 01 00 00; documentation only). The dashboard, rebooting after a system update, sends
            // 82 04 30 64. Byte 1 04: a reboot, the machine powered on again between frames with the
            // flash as this run wrote it (core::reboot); bytes 2-3 have no source (reported). 01:
            // power off, a stop. No reply either way.
            if (m[1] == 0x04) {
                report_unmodelled("xbox360 SMC", "power (82h 04): a reboot, taken between frames; bytes 2-3 not modelled (byte 2 << 8 | byte 3)",
                                  static_cast<u32>(m[2]) << 8 | m[3]);
                reboot_asked.store(true, std::memory_order_release);
                return true;
            }
            std::snprintf(why, why_size, m[1] == 0x01 ? "SMC 82h 01: the system powered itself off"
                                                      : "SMC 82h %02x: a power request other than reboot (04) and off (01)",
                          m[1]);
            return false;
        case 0x16: {
            // The address the infrared receiver listens to, the remote control's channel (libxenon's and Free60's lists of
            // commands name 16h so, and 95h the one that sets it; the reply's layout inferred: its first byte). The 17559
            // dashboard asks as its console settings reach "Remote Control": a player's machine stopped there, 2027-01-01.
            message reply{0x16, ir_address};
            report_unmodelled("xbox360 SMC", "the remote control's address (16h): the one last set (95h), 0 at first (no source for a console's own)", ir_address);
            print_message("->", reply);
            queue_reply(reply);
            return true;
        }
        case 0x95:
            ir_address = m[1];
            report_unmodelled("xbox360 SMC", "the remote control's address set (95h): kept, no receiver modelled", m[1]);
            return true;
        case 0x1e: {
            // Sent by the 17559 XAM (0x816B6B2C) after 12h where that reply's byte 1 high nibble is
            // 4 or more (or 2 or 3 with a high enough bytes 2-3). It reads reply bytes 1-4 as a word:
            // 0 ends there (the feature absent); else it sends 20h with bytes 1-12 back and goes on
            // to what looks like a signed exchange. No source names the command: a reply of 1Eh and
            // zeros, the feature absent.
            message reply{0x1e};
            report_unmodelled("xbox360 SMC", "command 1Eh (the 17559 XAM's; no source): replied 1Eh and zeros (taken as absent)");
            print_message("->", reply);
            queue_reply(reply);
            return true;
        }
        case 0x9a:
            // New in the 17559 kernel (0x800BDD40, from its EDRAM set-up at 0x800CBC18): bytes 1-3
            // from its argument, byte 1 4Ah or 52h, sent with no reply asked (no reply buffer to
            // 0x80067F48). No source names it; the bytes look like temperatures. Kept, no reply.
            report_unmodelled("xbox360 SMC", "command 9Ah (the 17559 kernel's; no source, no reply asked): kept, no "
                                             "effect (bytes 1-3)", static_cast<u32>(m[1]) << 16 | m[2] << 8 | m[3]);
            return true;
        case 0x9d:
        case 0x9f: {
            // The 17559 kernel's bug check (0x800716E8: its code and four parameters kept at
            // 0x801A5920) tells the SMC of itself where the SMC's 12h version is recent enough:
            // 9D with the code and parameters 1 and 2, then 9F with parameters 3 and 4 and a word
            // from 0x80071690, each a big-endian word from byte 1, no reply asked (the sender at
            // 0x80067F48 given no reply buffer). Read from the kernel's code; no source names
            // either. So the guest crashed: 9D printed, 9F stops the machine with the bug check
            // (which would otherwise halt the console). Dishonored's 1Eh (an exception not
            // handled): C0000005, an access violation, at 8273B748, writing (1) address 0.
            const auto word = [&](u32 at) { return static_cast<u32>(m[at]) << 24 | m[at + 1] << 16 | m[at + 2] << 8 | m[at + 3]; };
            if (m[0] == 0x9d) {
                bug_check[0] = word(1), bug_check[1] = word(5), bug_check[2] = word(9);
                std::fprintf(stderr, "[xbox360] the guest crashed: the kernel's bug check %Xh (%08X, %08X, ...), told the SMC (9Dh)\n",
                             bug_check[0], bug_check[1], bug_check[2]);
                return true;
            }
            std::snprintf(why, why_size, "the guest crashed: the kernel's bug check %Xh (%08X, %08X, %08X, %08X)%s", bug_check[0],
                          bug_check[1], bug_check[2], word(1), word(5),
                          bug_check[0] == 0x1e ? ": an exception not handled (its code, its address, then its information)" : "");
            return false;
        }
        case 0x90: {
            // New in the 17559 kernel: its first, 90 81 (0x80069E20, between POST 78h and 79h, before
            // XAM loads; skipped where XboxHardwareInfo's flags have bit 3), asks a reply and reads
            // byte 2's bit 6 and byte 3, setting its flag at 0x8017CDF0 from them; its other two
            // (0x8006A004, 0x8006A124) send 90 80|n with data. The kernel takes 90h's answer as an
            // SMC event, not a reply: its sender (0x80067F48) parks a 90h's reply buffer and event
            // apart from the others' and waits, and its dispatcher (0x80068C94) hands a message
            // 83 44 (an event, code 44h) to that waiter (0x80068EFC); a 90h-led reply matches no
            // waiter, and the boot waited there for good. No source names the command or the
            // event's bytes: 83 44 and zeros, which leaves the flag clear, for each 90h (by byte 1);
            // the dispatcher drops it where no 90h waits.
            message reply{0x83, 0x44};
            report_unmodelled("xbox360 SMC", "command 90h (the 17559 kernel's; no source): answered by event 83 44 and zeros, by byte 1", m[1]);
            print_message("->", reply);
            queue_reply(reply);
            return true;
        }
        default:
            // None of these stops the machine (to 2027-01-01 each did, a player's game with it). A question (below 80h: every one
            // known is) is answered by its own number and zeros, as 1Eh is, so that whoever asked does not wait for ever; what
            // is set (80h and up) has no reply.
            report_unmodelled("xbox360 SMC", "a command with no documented reply: a question (below 80h) answered by its number and zeros, "
                                             "another dropped, by command", m[0]);
            if (m[0] < 0x80) {
                message reply{m[0]};
                print_message("->", reply);
                queue_reply(reply);
            }
            return true;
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
        case 0x50: value = smi_status; return true;
        case 0x58: value = smi_ack; return true;
        case 0x5c:
            if (!smi_enable_written) report_unmodelled("xbox360 SMC", "SMI interrupt enable (+0x5C) read before written: reads 0");
            value = smi_enable;
            return true;
        case 0x64:
            if (!clock_enable_written) report_unmodelled("xbox360 SMC", "clock interrupt enable (+0x64) read before written: reads 0");
            value = clock_enable;
            return true;
        case 0x6c:
            if (!clock_status_written) report_unmodelled("xbox360 SMC", "clock interrupt status (+0x6C) read before written: reads 0");
            value = clock_status;
            return true;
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
        case 0x50:
            report_unmodelled("xbox360 SMC", "SMI interrupt status (+0x50) written: kept", value);
            smi_status = value;
            return true;
        case 0x58:
            report_unmodelled("xbox360 SMC", "SMI interrupt acknowledge (+0x58) written: clears the pending status (inferred)",
                              value);
            smi_ack = value;
            smi_status = 0;
            return true;
        case 0x5c:
            if (value & ~SMI_ENABLED)
                report_unmodelled("xbox360 SMC", "SMI interrupt enable (+0x5C) written with bits besides 0xC: kept", value);
            // Turned on with a reply there (inferred): its interrupt now, or none would come for it nor for those behind it.
            if (const bool was = smi_enable & SMI_ENABLED; smi_enable = value, !was && !replies.empty()) show_reply();
            smi_enable_written = true;
            return true;
        case 0x64:
            if (value != 0 && value != CLOCK_ENABLED)
                report_unmodelled("xbox360 SMC", "clock interrupt enable (+0x64) written with bits besides 0x10000000: kept, "
                                                 "only that bit modelled", value);
            clock_enable = value;
            clock_enable_written = true;
            return true;
        case 0x68:
            // Clears the clock interrupt enable's bits written (inferred). The 4532 kernel has one
            // routine that starts the SMC's clock (0x80063F90: +0x6C armed, its clock routine, then
            // 0x10000000 to +0x64) and one that stops it (0x80064028: +0x6C 0, another clock
            // routine, then 0x10000000 to +0x68); it never writes 0 to +0x64 nor reads +0x64 or
            // +0x68, so the two are taken as an enable register's set and clear.
            report_unmodelled("xbox360 SMC", "clock interrupt enable clear (+0x68) written: clears those enable bits (inferred)", value);
            clock_enable &= ~value;
            clock_enable_written = true;
            return true;
        case 0x6c:
            if (value != 0 && value != CLOCK_ARMED && value != CLOCK_TAKEN)
                report_unmodelled("xbox360 SMC", "clock interrupt status (+0x6C) written with a value not seen (1 arms it)", value);
            clock_status = value;
            clock_status_written = true;
            if (value == CLOCK_ARMED && clock_owed && clock_enable == CLOCK_ENABLED) {
                --clock_owed, ++clock_made_up;
                clock_status = CLOCK_TAKEN;
                clock_raise = true;
            }
            return true;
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
                if (!replies.empty()) show_reply();
                return true;
            }
            break;
        default: break;
    }
    std::snprintf(why, why_size, "PCI SMC BAR0 +0x%x: write of %08x not modelled", offset, value);
    return false;
}

} // namespace XBOX360::SMC
