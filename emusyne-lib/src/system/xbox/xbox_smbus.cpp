#include "xbox_bus.h"
#include "helpers/host_time_zone.h"
#include "helpers/sha1.h"
#include <algorithm>
#include <cstdio>
#include <ctime>

namespace XBOX {
namespace {
void rc4(const u8 *key, size_t key_size, u8 *data, size_t size) {
    u8 s[256];
    for (u32 n = 0; n < 256; ++n) s[n] = static_cast<u8>(n);
    for (u32 n = 0, j = 0; n < 256; ++n) { j = (j + s[n] + key[n % key_size]) & 255; std::swap(s[n], s[j]); }
    for (size_t n = 0, i = 0, j = 0; n < size; ++n) {
        i = (i + 1) & 255; j = (j + s[i]) & 255; std::swap(s[i], s[j]);
        data[n] ^= s[(s[i] + s[j]) & 255];
    }
}

// The EEPROM's section checksum: a 64-bit sum of its words folded with its carry, inverted.
u32 eeprom_checksum(const u8 *data, size_t size) {
    u32 high = 0, low = 0;
    for (size_t n = 0; n + 4 <= size; n += 4) {
        const u32 v = u32{data[n]} | (u32{data[n + 1]} << 8) | (u32{data[n + 2]} << 16) | (u32{data[n + 3]} << 24);
        const u64 sum = ((u64{high} << 32) | low) + v;
        high = static_cast<u32>(sum >> 32); low += v;
    }
    return ~(high + low);
}

void put32(u8 *at, u32 v) { for (u32 n = 0; n < 4; ++n) at[n] = static_cast<u8>(v >> (8 * n)); }
u32 le32(const u8 *at) { return u32{at[0]} | (u32{at[1]} << 8) | (u32{at[2]} << 16) | (u32{at[3]} << 24); }
// The key that seals the protected section: revision 1.0's (kernels 3944 to 4627) is this one; 1.1 to 1.5's
// (4817 to 5713) and 1.6's (5838) are known only by SHA-1's state after each HMAC pad block (xemu,
// hw/xbox/eeprom_generation.c, after Xbox Linux, "The Middle Message"; kernels from xboxdevwiki.net,
// Hardware Revisions).
constexpr u8 eeprom_key_1_0[16]{0x2a, 0x3b, 0xad, 0x2c, 0xb1, 0x94, 0x4f, 0x93, 0xaa, 0xcd, 0xcd, 0x7e, 0x0a, 0xc2, 0xee, 0x5a};
struct EEPROM_KEY_STATES {
    std::array<u32, 5> inner, outer;
};
constexpr EEPROM_KEY_STATES eeprom_key_1_1_to_1_5{
    {0x39b06e79, 0xc9bd25e8, 0xdbc6b498, 0x40b4389d, 0x86bbd7ed},
    {0x9b49bed3, 0x84b430fc, 0x6b8749cd, 0xebfe5fe5, 0xd96e7393}};
constexpr EEPROM_KEY_STATES eeprom_key_1_6{
    {0x8058763a, 0xf97d4e0e, 0x865a9762, 0x8a3d920d, 0x08995b2c},
    {0x01075307, 0xa2f1e037, 0x1186eeea, 0x88da9992, 0x168a5609}};
const std::array<sha1::hmac_key, 3> &eeprom_keys() {
    static const std::array<sha1::hmac_key, 3> keys{sha1::hmac_key(eeprom_key_1_0),
        sha1::hmac_key(eeprom_key_1_1_to_1_5.inner, eeprom_key_1_1_to_1_5.outer),
        sha1::hmac_key(eeprom_key_1_6.inner, eeprom_key_1_6.outer)};
    return keys;
}

// The protected section, 14h-2Fh in the clear (14h confounder, 1Ch HDD key, 2Ch region). 00h holds
// the HMAC of the plain section, which is sealed with RC4 under HMAC(key, that HMAC).
using protected_section = std::array<u8, 0x30 - 0x14>;
void seal_protected(std::array<u8, 256> &e, const protected_section &plain, const sha1::hmac_key &key) {
    const auto mac = key.sign(plain);
    std::copy(mac.begin(), mac.end(), e.begin());
    std::copy(plain.begin(), plain.end(), e.begin() + 0x14);
    const auto rc4_key = key.sign(mac);
    rc4(rc4_key.data(), rc4_key.size(), &e[0x14], plain.size());
}

const sha1::hmac_key *open_protected(const std::array<u8, 256> &e, protected_section &plain) {
    for (const sha1::hmac_key &key : eeprom_keys()) {
        std::copy(e.begin() + 0x14, e.begin() + 0x30, plain.begin());
        const auto rc4_key = key.sign({e.data(), 20});
        rc4(rc4_key.data(), rc4_key.size(), plain.data(), plain.size());
        const auto mac = key.sign(plain);
        if (std::equal(mac.begin(), mac.end(), e.begin())) return &key;
    }
    return nullptr;
}
}

std::array<u8, 256> default_eeprom() {
    std::array<u8, 256> e{};
    // The region North America.
    protected_section plain{};
    put32(&plain[0x2c - 0x14], 1);
    seal_protected(e, plain, eeprom_keys()[0]);
    // The factory section (its checksum at 30h covers 34h-5Fh).
    for (u32 n = 0; n < 12; ++n) e[0x34 + n] = '0'; // serial number
    static constexpr u8 mac_address[6]{0x00, 0x50, 0xf2, 0x00, 0x00, 0x01};
    std::copy(std::begin(mac_address), std::end(mac_address), e.begin() + 0x40);
    put32(&e[0x58], 0x00400100); // video standard: NTSC-M
    put32(&e[0x30], eeprom_checksum(&e[0x34], 0x60 - 0x34));
    // The user section (its checksum at 60h covers 64h-BFh): English; the dashboard asks the rest.
    put32(&e[0x90], 1);
    put32(&e[0x60], eeprom_checksum(&e[0x64], 0xc0 - 0x64));
    return e;
}

bool eeprom_region(const std::array<u8, 256> &e, u32 &region) {
    protected_section plain;
    if (!open_protected(e, plain)) return false;
    region = le32(&plain[0x2c - 0x14]);
    return true;
}

bool eeprom_hdd_key(const std::array<u8, 256> &e, std::array<u8, 16> &key) {
    protected_section plain;
    if (!open_protected(e, plain)) return false;
    std::copy_n(plain.begin() + (0x1c - 0x14), key.size(), key.begin());
    return true;
}

bool set_eeprom_hdd_key(std::array<u8, 256> &e, const std::array<u8, 16> &key) {
    protected_section plain;
    const sha1::hmac_key *sealed_with = open_protected(e, plain);
    if (!sealed_with) return false;
    std::copy(key.begin(), key.end(), plain.begin() + (0x1c - 0x14));
    seal_protected(e, plain, *sealed_with);
    return true;
}

bool apply_console_settings(std::array<u8, 256> &e, const console_settings &settings, const host_time_zone *zone) {
    const auto before = e;
    const auto get32 = [&](u32 at) { return le32(&e[at]); };
    u32 video = get32(0x94), audio = get32(0x98), other = get32(0xb8);
    // Europe also allows 60 Hz: the dashboard's PAL60 switch.
    protected_section plain;
    const sha1::hmac_key *sealed_with = settings.region >= 1 && settings.region <= 3 ? open_protected(e, plain) : nullptr;
    if (sealed_with) {
        static constexpr u32 regions[3]{1, 2, 4}, standards[3]{0x00400100, 0x00400200, 0x00800300};
        const u32 region = regions[settings.region - 1], standard = standards[settings.region - 1];
        if (le32(&plain[0x2c - 0x14]) != region) {
            put32(&plain[0x2c - 0x14], region);
            seal_protected(e, plain, *sealed_with);
        }
        if (get32(0x58) != standard) {
            put32(&e[0x58], standard);
            put32(&e[0x30], eeprom_checksum(&e[0x34], 0x60 - 0x34));
        }
        if (settings.region == 3) video |= 0x00400000;
    }
    if (settings.video_mode >= 1 && settings.video_mode <= 3)
        video = (video & ~0x00110000u) | (settings.video_mode == 2 ? 0x00100000u : settings.video_mode == 3 ? 0x00010000u : 0u);
    if (settings.hd_modes >= 1 && settings.hd_modes <= 4) {
        static constexpr u32 modes[4]{0, 0x00080000, 0x000a0000, 0x000e0000};
        video = (video & ~0x000e0000u) | modes[settings.hd_modes - 1];
    }
    if (settings.audio_mode >= 1 && settings.audio_mode <= 3) audio = (audio & ~0xffu) | static_cast<u32>(settings.audio_mode == 2 ? 1 : settings.audio_mode == 3 ? 2 : 0);
    if (settings.digital_audio >= 1 && settings.digital_audio <= 3)
        audio = (audio & ~0x00030000u) | (settings.digital_audio == 2 ? 0x00010000u : settings.digital_audio == 3 ? 0x00030000u : 0u);
    put32(&e[0x94], video); put32(&e[0x98], audio);
    if (settings.time_zone == 1 && zone) {
        for (u32 at = 0x64; at < 0x90; ++at) e[at] = 0;
        put32(&e[0x64], static_cast<u32>(zone->bias));
        std::copy_n(zone->standard_name, 4, &e[0x68]); std::copy_n(zone->daylight_name, 4, &e[0x6c]);
        const auto put_rule = [&](u32 at, const host_time_zone::rule &r) {e[at]=r.month;e[at+1]=r.week;e[at+2]=r.weekday;e[at+3]=r.hour; };
        put_rule(0x78, zone->standard_date); put_rule(0x7c, zone->daylight_date);
        put32(&e[0x88], static_cast<u32>(zone->standard_bias)); put32(&e[0x8c], static_cast<u32>(zone->daylight_bias));
        other = zone->daylight() ? other & ~2u : other | 2u;
        put32(&e[0xb8], other);
    }
    if (e == before) return false;
    put32(&e[0x60], eeprom_checksum(&e[0x64], 0xc0 - 0x64));
    return true;
}

bool core::smbus_irq_pending() const {
    // Host completion and every terminal error share HCYC_EN. Busy is not
    // an interrupt source. The MCPX routes this level separately from SCI.
    return (smbus.control & 0x10) && (smbus.status & 0x37);
}

void core::update_smbus_interrupt() {
    set_device_irq(irq_source::smbus, smbus_irq_pending());
}

i32 core::smbus_region(u16 port, u8 width) const {
    if (!(smbus_pci.command & 1) || !width) return -1;
    for (u32 n = 0; n < 3; ++n) {
        const u32 base = smbus_pci.bars[n] & ~1u, size = n == 2 ? 32 : 16;
        if (port >= base && static_cast<u64>(port) + width <= static_cast<u64>(base) + size) return n;
    }
    return -1;
}

bool core::smbus_read(u16 port, u8 width, u32 &value) const {
    const i32 region = smbus_region(port, width);
    if (region < 1) return false;
    const u32 offset = port - (smbus_pci.bars[region] & ~1u);
    if (region == 2) {
        if (offset || width != 1 || !smbus.bar2_written) return false;
        value = smbus.bar2_control; return true;
    }
    if (width != 1 && width != 2) return false;
    switch (offset) {
        case 0: value = smbus.status; return true;
        case 1: if (width != 1) return false; value = 0; return true;
        case 2: value = smbus.control; return true;
        case 3: if (width != 1) return false; value = 0; return true;
        case 4: value = smbus.address; return true;
        case 5: if (width != 1) return false; value = 0; return true;
        case 6: value = width == 1 ? smbus.data & 255 : smbus.data; return true;
        case 7: if (width != 1) return false; value = smbus.data >> 8; return true;
        case 8: if (width != 1) return false; value = smbus.command; return true;
        default: return false;
    }
}

bool core::smbus_write(u16 port, u8 width, u32 value) {
    const i32 region = smbus_region(port, width);
    if (region < 1) return false;
    const u32 offset = port - (smbus_pci.bars[region] & ~1u);
    if (region == 2) {
        // Observed firmware write and real 1.3 readback; clock meaning unknown.
        if (offset || width != 1 || value != 0x70) return false;
        smbus.bar2_control = value; smbus.bar2_written = true; return true;
    }
    if (width != 1 && width != 2) return false;
    switch (offset) {
        case 0: smbus.status &= ~(value & 0x37); update_smbus_interrupt(); return true;
        case 1: return width == 1 && value == 0;
        case 2: {
            // START and ABORT are commands; cycle type and interrupt enable retain their value.
            if (value & ~0x3fu || (value & 7) > 3) return false;
            if (value & 0x20) {
                if (smbus.pending) { smbus.pending = false; smbus.status = (smbus.status & ~8u) | 1; }
                smbus.control = value & 0x17; update_smbus_interrupt(); return true;
            }
            if ((value & 8) && !smbus.pending && (smbus.address >> 1) >= 0x78) return false;
            smbus.control = value & 0x17; update_smbus_interrupt();
            if (!(value & 8) || smbus.pending) return true;
            smbus.request = {smbus.address, smbus.command, static_cast<u8>(value & 7), smbus.data, port};
            smbus.pending = true; smbus.status |= 8;
            // Address/command/data bytes plus ACK bits; START/STOP allowance.
            const u32 type = value & 7;
            const u32 bytes = type == 0 ? 1 : type == 1 ? 2 : (smbus.address & 1)                   ? type + 2 : type + 1;
            const u64 start = now();
            smbus.address_at = start + 10 * smbus_bit_ticks; // START + address/ACK
            smbus.due = start + (bytes * 9 + 2) * smbus_bit_ticks;
            schedule_deadline(smbus.due);
            cpu.refresh_scheduler_deadline(); return true;
        }
        case 3: return width == 1 && value == 0;
        case 4: if (value > 255) return false; smbus.address = value; return true;
        case 5: return width == 1 && value == 0;
        case 6: smbus.data = width == 1 ? (smbus.data & 0xff00) | (value & 255) : value; return true;
        case 7: if (width != 1) return false; smbus.data = (smbus.data & 255) | ((value & 255) << 8); return true;
        case 8: if (width != 1) return false; smbus.command = value; return true;
        default: return false;
    }
}

void core::hold_ide_for_cpu() {
    if (!ide_done_at || !ide_done_cpu) return;
    const u64 had = cpu_time_now();
    if (had >= ide_done_cpu) return;
    const u64 board = std::max(master_cycles, board_at(dynamic.host.counter()));
    const u64 look = board + std::max<u64>(ide_done_cpu - had, ide_cpu_wait_ticks);
    if (look > ide_done_at) {
        ide_done_at = look;
        schedule_deadline(ide_done_at);
    }
}

void core::hold_smc_for_cpu() {
    if (smc.boot != SMC::core::boot_state::challenge || !smc_challenge_cpu) return;
    const u64 had = cpu_time_now();
    if (had >= smc_challenge_cpu) return;
    const u64 board = std::max(master_cycles, board_at(dynamic.host.counter()));
    const u64 look = board + std::max<u64>(smc_challenge_cpu - had, ide_cpu_wait_ticks);
    if (look > smc.challenge_due) {
        smc.challenge_due = look;
        schedule_deadline(smc.challenge_due);
    }
}

void core::advance_smc(u64 now) {
    const bool waiting = smc.boot == SMC::core::boot_state::waiting_ram;
    if (dynamic.enabled && smc.boot == SMC::core::boot_state::challenge && now >= smc.challenge_due) {
        const u64 had = cpu_time_now();
        if (had < smc_challenge_cpu)
            smc.challenge_due = now + std::max<u64>(smc_challenge_cpu - had, timing_hz / 1'000'000);
    }
    smc.advance(now);
    if (waiting && smc.boot == SMC::core::boot_state::challenge)
        smc_challenge_cpu = dynamic.enabled ? cpu_time_now() + SMC::core::challenge_ticks * 40 : 0;
}

void core::complete_smbus(u64 now) {
    if (!smbus.pending || now < smbus.due) return;
    const auto &r = smbus.request;
    const u8 slave = r.address >> 1;
    if (slave == 0x10 && r.type == 2) {
        u8 data = r.data;
        smc.tray_state = smc.tray_open ? SMC::core::tray_opened :
            ata.optical.present() ? SMC::core::tray_loaded : SMC::core::tray_empty;
        if (smc.transfer(r.address & 1, r.command, data)) {
            if (r.address & 1) smbus.data = (smbus.data & 0xff00) | data;
            smbus.pending = false; smbus.status = (smbus.status & ~8u) | 0x10;
            smbus.completed_at = now; ++smbus.transactions; update_smbus_interrupt();
            if (smc.tray_request != SMC::core::tray_operation::none) {
                move_tray(smc.tray_request == SMC::core::tray_operation::open);
                smc.tray_request = SMC::core::tray_operation::none;
            }
            return;
        }
    }
    if (slave == 0x45 && r.type == 2) {
        if (r.address & 1) smbus.data = (smbus.data & 0xff00) | encoder.registers[r.command];
        else encoder.registers[r.command] = r.data;
        smbus.pending = false; smbus.status = (smbus.status & ~8u) | 0x10;
        smbus.completed_at = now; ++smbus.transactions; update_smbus_interrupt(); return;
    }
    if (slave == 0x54) {
        u16 data = r.data;
        const auto result = eeprom.transfer(r.address & 1, r.type, r.command, data, smbus.address_at, smbus.due);
        publish_eeprom();
        if (result != eeprom_device::result::unavailable) {
            if ((r.address & 1) && result == eeprom_device::result::ack) smbus.data = data;
            smbus.pending = false;
            smbus.status = (smbus.status & ~8u) | (result == eeprom_device::result::ack ? 0x10 : 4);
            smbus.completed_at = now; ++smbus.transactions; update_smbus_interrupt(); return;
        }
    }
    // These components exist on this board.
    if (slave == 0x10 || slave == 0x4c || slave == 0x54) {
        std::printf("SMC-DIAG slave=%02x type=%u rw=%u cmd=%02x data=%02x port=%04x\n", slave, r.type, r.address & 1, r.command, r.data, r.port);
        fail(access_kind::device_transfer, r.port, 8 | r.type, 1); return;
    }
    smbus.pending = false; smbus.status = (smbus.status & ~8u) | 4; // absent slave: no ACK
    smbus.completed_at = now; ++smbus.transactions; update_smbus_interrupt();
}
}
