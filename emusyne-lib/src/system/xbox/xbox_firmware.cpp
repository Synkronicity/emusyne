#include "xbox_bus.h"
#include "helpers/machine_nvram.h"
#include <algorithm>
#include <cstdio>
#include <cstring>

namespace XBOX {
bool core::load_firmware(std::span<const u8> bios, std::span<const u8> boot) {
    // Real flash capacities.
    if ((bios.size() != 256 * 1024 && bios.size() != 512 * 1024 && bios.size() != 1024 * 1024) ||
        boot.size() != mcpx.size()) {
        firmware_ready = false;
        return false;
    }
    flash.assign(bios.begin(), bios.end());
    std::copy(boot.begin(), boot.end(), mcpx.begin());
    firmware_ready = true;
    reset();
    return true;
}

void core::load_BIOS(multi_file_set &files) {
    apu.ep.encoder_rom.reset();
    apu.ep.y_rom_image.reset();
    apu.ep.y_rom = {};
    apu.ep.reset();
    // No dolby_ep.bin: DirectSound loads the game's own Dolby program into the EP at boot.
    std::span<const u8> bios, boot, console;
    bool console_supplied = false;
    for (auto &file : files.files) {
        const auto bytes = std::span(static_cast<const u8 *>(file.buf.ptr), file.buf.size);
        if (!std::strcmp(file.name, "mcpx_1.0.bin")) boot = bytes;
        else if (!std::strcmp(file.name, "Complex_4627.bin")) bios = bytes;
        else if (!std::strcmp(file.name, "eeprom.bin")) {
            console = bytes;
            console_supplied = true;
        }
    }
    smbus.eeprom = {};
    eeprom_from_file = console_supplied;
    if (console_supplied && !smbus.eeprom.load(console)) {
        firmware_ready = false;
        return;
    }
    if (!console_supplied) {
        const auto generated_eeprom = default_eeprom();
        smbus.eeprom.load(generated_eeprom);
    }
    bind_machine_nvram();
    // The EP's Y ROM: the Dolby Digital encoder's tables, from ATSC A/52.
    apu.ep.load_computed_y_rom();
    load_firmware(bios, boot);
}

void core::bind_machine_nvram() {
    u8 *nvram = nvram_record;
    if (!nvram) return;
    u8 *stored_bytes = machine_nvram::bytes(nvram);
    const u64 stored = machine_nvram::stored(nvram);
    if (stored >= nvram_cmos) smbus.eeprom.load({stored_bytes + nvram_eeprom, smbus.eeprom.bytes.size()});
    else if (!smbus.eeprom.loaded) return;
    if (stored < nvram_bytes) {
        std::array<u8, nvram_bytes> bytes{};
        std::copy(smbus.eeprom.bytes.begin(), smbus.eeprom.bytes.end(), bytes.begin() + nvram_eeprom);
        std::copy(rtc.chip.ram, rtc.chip.ram + sizeof rtc.chip.ram_internal, bytes.begin() + nvram_cmos);
        machine_nvram::store(nvram, bytes);
        std::fprintf(stderr, "Xbox machine: its EEPROM and CMOS are kept beside its disk from now on, starting from %s\n",
                     stored ? "the EEPROM it kept" : eeprom_from_file ? "the firmware folder's eeprom.bin"
                                                                     : "a generated EEPROM (no eeprom.bin)");
    }
    rtc.chip.ram = stored_bytes + nvram_cmos;
    rtc.chip.ram_size = sizeof rtc.chip.ram_internal;
}

void core::release_machine_nvram() {
    publish_eeprom();
    if (rtc.chip.ram != rtc.chip.ram_internal) {
        std::memcpy(rtc.chip.ram_internal, rtc.chip.ram, sizeof rtc.chip.ram_internal);
        rtc.chip.ram = rtc.chip.ram_internal;
    }
    nvram_record = nullptr;
}

void core::publish_eeprom() {
    if (!smbus.eeprom.dirty) return;
    if (nvram_record && machine_nvram::stored(nvram_record) >= nvram_cmos) {
        // What the console settings given for this launch alone changed, and the guest has not written since, is kept
        // as it was: the protected section (00h-2Fh) as a whole, and a checksum recomputed only where the guest's own
        // writes meet the bytes put back.
        std::array<u8, 256> keep = smbus.eeprom.bytes;
        const auto &written = smbus.eeprom.written;
        bool sealed_written = false;
        for (size_t at = 0; at < 0x30; ++at) sealed_written |= eeprom_launch_byte[at] && written[at];
        bool back_low = false, back_high = false, written_low = false, written_high = false;
        for (size_t at = 0; at < keep.size(); ++at) {
            if (at >= 0x34 && at < 0x60) written_low |= written[at];
            if (at >= 0x64 && at < 0xc0) written_high |= written[at];
            if (!eeprom_launch_byte[at] || written[at] || keep[at] != eeprom_launched[at] || (at < 0x30 && sealed_written)) continue;
            keep[at] = eeprom_kept[at];
            back_low |= at >= 0x34 && at < 0x60;
            back_high |= at >= 0x64 && at < 0xc0;
        }
        const auto reseal = [&](size_t at, size_t from, size_t to) {
            const u32 sum = eeprom_section_checksum(&keep[from], to - from);
            for (u32 n = 0; n < 4; ++n) keep[at + n] = static_cast<u8>(sum >> (8 * n));
        };
        if (back_low && written_low) reseal(0x30, 0x34, 0x60);
        if (back_high && written_high) reseal(0x60, 0x64, 0xc0);
        std::memcpy(machine_nvram::bytes(nvram_record) + nvram_eeprom, keep.data(), keep.size());
    }
    smbus.eeprom.dirty = false;
}
}
