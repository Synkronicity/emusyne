#include "xbox_eeprom.h"
#include "helpers/sha1.h"
#include <algorithm>
#include <random>

namespace XBOX {
namespace {
void rc4(const u8 *key, size_t key_size, u8 *data, size_t size) {
    u8 s[256];
    for (u32 n = 0; n < 256; ++n) s[n] = static_cast<u8>(n);
    for (u32 n = 0, j = 0; n < 256; ++n) {
        j = (j + s[n] + key[n % key_size]) & 255;
        std::swap(s[n], s[j]);
    }
    for (size_t n = 0, i = 0, j = 0; n < size; ++n) {
        i = (i + 1) & 255;
        j = (j + s[i]) & 255;
        std::swap(s[i], s[j]);
        data[n] ^= s[(s[i] + s[j]) & 255];
    }
}

// The EEPROM's section checksum: a 64-bit sum of its words folded with its carry, inverted.
u32 eeprom_checksum(const u8 *data, size_t size) {
    u32 high = 0, low = 0;
    for (size_t n = 0; n + 4 <= size; n += 4) {
        const u32 v = u32{data[n]} | (u32{data[n + 1]} << 8) | (u32{data[n + 2]} << 16) | (u32{data[n + 3]} << 24);
        const u64 sum = ((u64{high} << 32) | low) + v;
        high = static_cast<u32>(sum >> 32);
        low += v;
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
void seal_protected(std::array<u8, 256> &eeprom, const protected_section &plain, const sha1::hmac_key &key) {
    const auto mac = key.sign(plain);
    std::copy(mac.begin(), mac.end(), eeprom.begin());
    std::copy(plain.begin(), plain.end(), eeprom.begin() + 0x14);
    const auto rc4_key = key.sign(mac);
    rc4(rc4_key.data(), rc4_key.size(), &eeprom[0x14], plain.size());
}

const sha1::hmac_key *open_protected(const std::array<u8, 256> &eeprom, protected_section &plain) {
    for (const sha1::hmac_key &key : eeprom_keys()) {
        std::copy(eeprom.begin() + 0x14, eeprom.begin() + 0x30, plain.begin());
        const auto rc4_key = key.sign({eeprom.data(), 20});
        rc4(rc4_key.data(), rc4_key.size(), plain.data(), plain.size());
        const auto mac = key.sign(plain);
        if (std::equal(mac.begin(), mac.end(), eeprom.begin())) return &key;
    }
    return nullptr;
}
}

constexpr u8 default_mac[6]{0x00, 0x50, 0xf2, 0x00, 0x00, 0x01};

std::array<u8, 256> default_eeprom() {
    std::array<u8, 256> eeprom{};
    // The region North America.
    protected_section plain{};
    put32(&plain[0x2c - 0x14], 1);
    seal_protected(eeprom, plain, eeprom_keys()[0]);
    // The factory section (its checksum at 30h covers 34h-5Fh).
    for (u32 n = 0; n < 12; ++n) eeprom[0x34 + n] = '0'; // serial number
    std::copy(std::begin(default_mac), std::end(default_mac), eeprom.begin() + 0x40);
    put32(&eeprom[0x58], 0x00400100); // video standard: NTSC-M
    put32(&eeprom[0x30], eeprom_checksum(&eeprom[0x34], 0x60 - 0x34));
    // The user section (its checksum at 60h covers 64h-BFh): English; the dashboard asks the rest.
    put32(&eeprom[0x90], 1);
    put32(&eeprom[0x60], eeprom_checksum(&eeprom[0x64], 0xc0 - 0x64));
    return eeprom;
}

console_identity random_console_identity() {
    std::random_device entropy;
    std::uniform_int_distribution<u32> byte(0, 255), digit(0, 9);
    console_identity id;
    const auto fill = [&](auto &bytes) {
        for (u8 &b : bytes) b = static_cast<u8>(byte(entropy));
    };
    const auto all = [](const auto &bytes, u8 value) {
        return std::all_of(bytes.begin(), bytes.end(), [value](u8 b) { return b == value; });
    };
    fill(id.confounder);
    fill(id.online_key);
    do {
        fill(id.hdd_key);
    } while (all(id.hdd_key, 0));
    do {
        for (u8 &c : id.serial) c = static_cast<u8>('0' + digit(entropy));
    } while (all(id.serial, '0'));
    // Neither default_eeprom()'s address nor 00:50:F2:00:00:00.
    id.mac = {0x00, 0x50, 0xf2, 0, 0, 0};
    do {
        for (u32 n = 3; n < 6; ++n) id.mac[n] = static_cast<u8>(byte(entropy));
    } while (id.mac[3] == 0 && id.mac[4] == 0 && id.mac[5] <= 1);
    return id;
}

bool set_console_identity(std::array<u8, 256> &eeprom, const console_identity &identity) {
    protected_section plain;
    const sha1::hmac_key *sealed_with = open_protected(eeprom, plain);
    if (!sealed_with) return false;
    std::copy(identity.confounder.begin(), identity.confounder.end(), plain.begin());
    std::copy(identity.hdd_key.begin(), identity.hdd_key.end(), plain.begin() + (0x1c - 0x14));
    seal_protected(eeprom, plain, *sealed_with);
    std::copy(identity.serial.begin(), identity.serial.end(), eeprom.begin() + 0x34);
    std::copy(identity.mac.begin(), identity.mac.end(), eeprom.begin() + 0x40);
    std::copy(identity.online_key.begin(), identity.online_key.end(), eeprom.begin() + 0x48);
    put32(&eeprom[0x30], eeprom_checksum(&eeprom[0x34], 0x60 - 0x34));
    return true;
}

std::array<u8, 256> new_console_eeprom() {
    std::array<u8, 256> eeprom = default_eeprom();
    set_console_identity(eeprom, random_console_identity());
    return eeprom;
}

bool eeprom_identity_shared(const std::array<u8, 256> &eeprom) {
    const auto all = [](auto first, auto last, u8 value) {
        return std::all_of(first, last, [value](u8 b) { return b == value; });
    };
    const auto serial = eeprom.begin() + 0x34;
    if (all(serial, serial + 12, '0') || all(serial, serial + 12, 0)) return true;
    std::array<u8, 16> key{};
    if (eeprom_hdd_key(eeprom, key) && all(key.begin(), key.end(), 0)) return true;
    return std::equal(std::begin(default_mac), std::end(default_mac), eeprom.begin() + 0x40);
}

bool eeprom_region(const std::array<u8, 256> &eeprom, u32 &region) {
    protected_section plain;
    if (!open_protected(eeprom, plain)) return false;
    region = le32(&plain[0x2c - 0x14]);
    return true;
}

bool eeprom_hdd_key(const std::array<u8, 256> &eeprom, std::array<u8, 16> &key) {
    protected_section plain;
    if (!open_protected(eeprom, plain)) return false;
    std::copy_n(plain.begin() + (0x1c - 0x14), key.size(), key.begin());
    return true;
}

bool set_eeprom_hdd_key(std::array<u8, 256> &eeprom, const std::array<u8, 16> &key) {
    protected_section plain;
    const sha1::hmac_key *sealed_with = open_protected(eeprom, plain);
    if (!sealed_with) return false;
    std::copy(key.begin(), key.end(), plain.begin() + (0x1c - 0x14));
    seal_protected(eeprom, plain, *sealed_with);
    return true;
}

bool apply_console_settings(std::array<u8, 256> &eeprom, const console_settings &settings, const host_time_zone *zone) {
    const auto before = eeprom;
    const auto get32 = [&](u32 at) { return le32(&eeprom[at]); };
    u32 video = get32(0x94), audio = get32(0x98), other = get32(0xb8);
    protected_section plain;
    const sha1::hmac_key *sealed_with = settings.region >= 1 && settings.region <= 3 ? open_protected(eeprom, plain) : nullptr;
    if (sealed_with) {
        static constexpr u32 regions[3]{1, 2, 4}, standards[3]{0x00400100, 0x00400200, 0x00800300};
        const u32 region = regions[settings.region - 1], standard = standards[settings.region - 1];
        if (le32(&plain[0x2c - 0x14]) != region) {
            put32(&plain[0x2c - 0x14], region);
            seal_protected(eeprom, plain, *sealed_with);
        }
        if (get32(0x58) != standard) {
            put32(&eeprom[0x58], standard);
            put32(&eeprom[0x30], eeprom_checksum(&eeprom[0x34], 0x60 - 0x34));
        }
    }
    // A PAL-I console allows 60 Hz too: the dashboard's PAL60 switch.
    if (get32(0x58) == 0x00800300 && settings.pal60 != 2)
        video = settings.pal60 == 1 ? video & ~0x00400000u : video | 0x00400000u;
    if (settings.video_mode >= 1 && settings.video_mode <= 3)
        video = (video & ~0x00110000u) | (settings.video_mode == 2 ? 0x00100000u : settings.video_mode == 3 ? 0x00010000u : 0u);
    if (settings.hd_modes >= 1 && settings.hd_modes <= 4) {
        static constexpr u32 modes[4]{0, 0x00080000, 0x000a0000, 0x000e0000};
        video = (video & ~0x000e0000u) | modes[settings.hd_modes - 1];
    }
    if (settings.audio_mode >= 1 && settings.audio_mode <= 3) audio = (audio & ~0xffu) | static_cast<u32>(settings.audio_mode == 2 ? 1 : settings.audio_mode == 3 ? 2 : 0);
    if (settings.digital_audio >= 1 && settings.digital_audio <= 3)
        audio = (audio & ~0x00030000u) | (settings.digital_audio == 2 ? 0x00010000u : settings.digital_audio == 3 ? 0x00030000u : 0u);
    if (settings.language >= 1 && settings.language <= 9) put32(&eeprom[0x90], static_cast<u32>(settings.language));
    put32(&eeprom[0x94], video);
    put32(&eeprom[0x98], audio);
    if (settings.time_zone == 1 && zone) {
        for (u32 at = 0x64; at < 0x90; ++at) eeprom[at] = 0;
        put32(&eeprom[0x64], static_cast<u32>(zone->bias));
        std::copy_n(zone->standard_name, 4, &eeprom[0x68]);
        std::copy_n(zone->daylight_name, 4, &eeprom[0x6c]);
        const auto put_rule = [&](u32 at, const host_time_zone::rule &r) {
            eeprom[at] = r.month;
            eeprom[at + 1] = r.week;
            eeprom[at + 2] = r.weekday;
            eeprom[at + 3] = r.hour;
        };
        put_rule(0x78, zone->standard_date);
        put_rule(0x7c, zone->daylight_date);
        put32(&eeprom[0x88], static_cast<u32>(zone->standard_bias));
        put32(&eeprom[0x8c], static_cast<u32>(zone->daylight_bias));
        other = zone->daylight() ? other & ~2u : other | 2u;
        put32(&eeprom[0xb8], other);
    }
    if (eeprom == before) return false;
    put32(&eeprom[0x60], eeprom_checksum(&eeprom[0x64], 0xc0 - 0x64));
    return true;
}
u32 eeprom_section_checksum(const u8 *data, size_t size) { return eeprom_checksum(data, size); }

void eeprom_device::without_launch(std::array<u8, 256> &e) const {
    const auto none_written = [&](size_t from, size_t to) {
        return std::none_of(written.begin() + from, written.begin() + to, [](bool w) { return w; });
    };
    if (launch_byte[0] && none_written(0, 0x30) && std::equal(e.begin(), e.begin() + 0x30, launched.begin()))
        std::copy(kept.begin(), kept.begin() + 0x30, e.begin());
    bool back_low = false, back_high = false;
    for (size_t at = 0x30; at < e.size(); ++at) {
        if (!launch_byte[at] || written[at] || e[at] != launched[at] || e[at] == kept[at]) continue;
        e[at] = kept[at];
        back_low |= at < 0x60;
        back_high |= at >= 0x60 && at < 0xc0;
    }
    if (back_low) put32(&e[0x30], eeprom_checksum(&e[0x34], 0x60 - 0x34));
    if (back_high) put32(&e[0x60], eeprom_checksum(&e[0x64], 0xc0 - 0x64));
}
}
