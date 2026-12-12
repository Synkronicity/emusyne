#pragma once
#include "component/misc/ata/ata.h"
#include "helpers/simplebuf.h"
#include "helpers/disc_reader.h"
#include <array>
#include <string>
#include <memory>
#include <vector>

namespace XBOX::IDE {
// A cable has independent device task files and transfer state.
struct channel {
    storage::resident_disk hdd, disc;
    disc_reader hdd_rd{};
    std::shared_ptr<void> hdd_source;
    disc_reader disc_rd{};
    std::shared_ptr<void> disc_source;
    SCSI::device optical;
    std::array<ATA::core, 2> drives;
    u8 selected{}, control{}, last_command{};
    u64 commands{};
    struct bus_master { u8 command{}, status{}; u32 table{}; };
    std::array<bus_master, 2> bus_masters{};
    bool sampled_irq{};
    channel() {
        drives[0].endpoint = ATA::core::endpoint_kind::disk;
        drives[0].resident = &hdd;
        drives[1].endpoint = ATA::core::endpoint_kind::packet;
        drives[1].cd = &optical;
        optical.ident = SCSI::personality::xbox;
        // A DVD drive with or without its disc: INQUIRY and the drive's pages describe a drive.
        optical.is_cdrom = optical.read_only = true;
        optical.block_size = 2048;
        for (auto &drive : drives) drive.dma_supported = true;
        reset();
    }
    channel(const channel &) = delete;
    channel &operator=(const channel &) = delete;
    void reset() {
        selected = control = last_command = 0;
        commands = 0;
        bus_masters = {};
        sampled_irq = false;
        for (auto &drive : drives) {
            drive.reset();
            drive.soft_reset();
        }
    }

    bool attach_hdd_reader(const disc_reader &reader, std::shared_ptr<void> owner,
                           bool (*read)(void *context, u64 offset, u8 *out, u64 bytes),
                           bool (*write)(void *context, u64 offset, const u8 *in, u64 bytes),
                           bool (*flush)(void *context),
                           disc_answers (*start)(void *context, u64 offset, u8 *out, u64 bytes),
                           disc_answers (*take)(void *context, u8 *out, u64 bytes),
                           disc_answers (*start_write)(void *context, u64 offset, const u8 *in, u64 bytes),
                           void (*drop)(void *context), void *context, std::string &error) {
        if (!reader.read_bytes || !reader.write_bytes || !reader.bytes || reader.bytes % 512) {
            error = "a hard disk must be readable, writable and whole 512-byte sectors";
            return false;
        }
        unmount_hdd();
        hdd_rd = reader;
        hdd_source = std::move(owner);
        auto &d = drives[0];
        d.resident = nullptr;
        d.image = nullptr;
        d.read_at = read;
        d.write_at = write;
        d.flush_at = flush;
        d.start_at = start;
        d.take_at = take;
        d.start_write_at = start_write;
        d.drop_at = drop;
        d.io_context = context;
        attach_hdd(reader.bytes);
        return true;
    }

    void unmount_hdd() {
        hdd = {};
        hdd_rd = {};
        hdd_source.reset();
        auto &d = drives[0];
        d.resident = &hdd;
        d.image = nullptr;
        d.read_at = nullptr;
        d.write_at = nullptr;
        d.flush_at = nullptr;
        d.start_at = nullptr;
        d.take_at = nullptr;
        d.start_write_at = nullptr;
        d.drop_at = nullptr;
        d.io_context = nullptr;
        d.image_size = 0;
        d.soft_reset();
    }

    void attach_hdd(u64 size) {
        auto &d = drives[0];
        d.image_size = size;
        d.heads = 16;
        d.spt = 63;
        d.cyls = std::min<u64>(16383, d.image_size / 512 / 16 / 63);
        d.soft_reset();
    }

    bool mount_disc(std::vector<u8> bytes, std::string &error) {
        if (bytes.empty() || bytes.size() % 2048) {
            error = "ISO must contain whole 2048-byte sectors";
            return false;
        }
        unmount_disc();
        if (!disc.load_raw(std::move(bytes), error)) return false;
        optical.attach_resident(disc, true);
        return true;
    }

    // A disc changes in the open tray while the machine runs: the drive's interface
    // is not reset, and the medium change reaches the host as a unit attention.
    bool attach_disc(const disc_reader &reader, std::shared_ptr<void> owner,
                     bool (*read)(void *context, u64 offset, u8 *out, u64 bytes),
                     disc_answers (*start)(void *context, u64 offset, u8 *out, u64 bytes),
                     disc_answers (*take)(void *context, u8 *out, u64 bytes), void *context, std::string &error) {
        if (!reader.read_bytes || !reader.bytes || reader.bytes % 2048) {
            error = "a disc must hold whole 2048-byte sectors";
            return false;
        }
        unmount_disc();
        disc_rd = reader;
        disc_source = std::move(owner);
        optical.attach_reader(read, context, reader.bytes, true);
        optical.start_at = start;
        optical.take_at = take;
        return true;
    }

    // An audio CD: its tracks of 2352-byte sectors in reader (offset = LBA * 2352), which read reads through.
    bool attach_audio_cd(std::vector<SCSI::device::audio_track> tracks, const disc_reader &reader, std::shared_ptr<void> owner,
                         bool (*read)(void *context, u64 offset, u8 *out, u64 bytes), void *context, std::string &error) {
        if (tracks.empty() || tracks.size() > 99 || !reader.read_bytes) {
            error = "an audio CD holds 1 to 99 tracks";
            return false;
        }
        unmount_disc();
        disc_rd = reader;
        disc_source = std::move(owner);
        optical.attach_audio(std::move(tracks), read, context);
        return true;
    }

    void unmount_disc() {
        optical.close();
        disc = {};
        disc_rd = {};
        disc_source.reset();
    }

    bool irq() const { return !(control & 6) && drives[selected].irq; }
    bool read(u16 port, u8 width, u32 &value) {
        auto &d = drives[selected];
        if (port == 0x1f0 && (width == 2 || width == 4)) {
            value = d.read_data16();
            if (width == 4) value |= static_cast<u32>(d.read_data16()) << 16;
            if (d.pending_next) d.next_sector_ready();
            return true;
        }
        if (width != 1) return false;
        if (port == 0x3f6) {
            value = d.status;
            return true;
        }
        if (port > 0x1f0 && port <= 0x1f7) {
            value = d.read_reg(port & 7);
            return true;
        }
        return false;
    }

    bool write(u16 port, u8 width, u32 value) {
        auto &d = drives[selected];
        if (port == 0x1f0 && (width == 2 || width == 4)) {
            d.write_data16(value);
            if (width == 4) d.write_data16(value >> 16);
            if (d.pending_next) d.next_sector_ready();
            return true;
        }
        if (width != 1) return false;
        if (port == 0x3f6) {
            if (value & ~0x0eu) return false; // nIEN/SRST plus obsolete bit3
            control = value;
            for (auto &drive : drives) drive.write_devctl(value);
            return true;
        }
        if (port <= 0x1f0 || port > 0x1f7) return false;
        const u8 reg = port & 7;
        if (reg == 7) {
            last_command = value;
            ++commands;
            if (value == 0x90) for (auto &drive : drives) drive.write_reg(reg, value);
            else if (!(d.status & 0x80)) d.write_reg(reg, value);
        } else {
            // Nonselected devices also latch parameters while not busy. A
            // selected device with DRQ ignores parameter changes (ATA table12).
            for (u8 n = 0; n < 2; ++n) if (!(drives[n].status & 0x80) && (n != selected || !(drives[n].status & 8)))
                drives[n].write_reg(reg, value);
            if (reg == 6 && !(d.status & 0x80)) selected = (value >> 4) & 1;
        }
        return true;
    }
};
}
