#pragma once

#include <cstdio>
#include <cstring>
#include <algorithm>
#include <chrono>
#include <vector>
#include "helpers/int.h"
#include "component/scsi/scsi_device.h"
#include "helpers/disc_reader.h"
#include "helpers/resident_disk.h"
#include "component/misc/ata/ata_timing.h"

namespace ATA {

// ATA/IDE ports 0x1F0-0x1F7 + 0x3F6, IRQ14. ATAPI is SCSI carried over the ATA task file: PACKET
// takes a 12-byte CDB through the data register. The registers change meaning during a packet
// command: the cylinder pair becomes a byte-count limit, and sector count becomes the "interrupt
// reason", bit0 C/D command-or-data, bit1 I/O direction.
struct core {
    enum class endpoint_kind { channel, disk, packet };
    endpoint_kind endpoint{endpoint_kind::channel};
    bool dma_supported{};
    // Each packet command printed with its status, sense and reply length (a machine's debug switch).
    bool trace_packets{};
    u8 transfer_mode{};
    bool dma_pending{}, dma_to_host{};
#if defined(PC_IRQ_CENSUS)
    u64 stat_soft_resets{}, stat_dma_commands{}, stat_sector_phases{};
#endif
    size_t dma_position{};
    std::vector<u8> dma_data;
    void finish_dma();
    storage::resident_disk *resident{};

    // A read or a flush the host has not finished: the drive is busy until take_late finds it over.
    enum class late_kinds : u8 { none, read, write, flush, packet };
    late_kinds late{late_kinds::none};
    // When the host was asked (late_begun): a request the guest drops, or one the host is slow over,
    // is told (late_report).
    std::chrono::steady_clock::time_point late_since{};
    void late_begun() { if (late != late_kinds::none) late_since = std::chrono::steady_clock::now(); }
    void late_report(const char *what) const;
    disc_answers (*start_at)(void *context, u64 offset, u8 *out, u64 bytes){};
    disc_answers (*take_at)(void *context, u8 *out, u64 bytes){};
    disc_answers (*start_write_at)(void *context, u64 offset, const u8 *in, u64 bytes){};
    void (*drop_at)(void *context){};
    void drop_late() {
        if (late != late_kinds::none) late_report("dropped by the guest (a new command or a reset) before the host finished it");
        if (late != late_kinds::none && drop_at) drop_at(io_context);
        late = late_kinds::none;
    }
    bool take_late();
    void finish_read(disc_answers answer);
    void finish_flush(disc_answers answer);
    void finish_write(disc_answers answer);
    void finish_packet(u8 st);

    u8 *image{};
    u64 image_size{};
    bool (*read_at)(void *context, u64 offset, u8 *out, u64 bytes){};
    bool (*write_at)(void *context, u64 offset, const u8 *in, u64 bytes){};
    // FLUSH CACHE: a drive without the command, an ATA-1 drive's, aborts it.
    bool (*flush_at)(void *context){};
    void *io_context{};
    u32 cyls{}, heads{}, spt{};
    // IDENTIFY's strings, as many characters as their fields (space-padded): serial 20, firmware
    // revision 8, model 40. A machine whose software checks them sets its own.
    const char *identity_serial{"EMU00000000000000000"};
    const char *identity_firmware{"1.0     "};
    const char *identity_model{"EMUSYNE HARD DISK                       "};

    // task-file registers
    u8 features{}, error{}, sec_count{}, lba0{}, lba1{}, lba2{}, drvhead{}, status{0x50}, devctl{};
    // status bits: BSY(0x80) DRDY(0x40) DWF(0x20) DSC(0x10) DRQ(0x08) CORR(0x04) IDX(0x02) ERR(0x01)

    SCSI::device *cd{};

    std::vector<u8> pkt_data;
    std::vector<u8> cdb_in;
    u32 pkt_pos{}, pkt_chunk_end{};
    bool cdb_phase{};
    u8 cdb[12]{};
    u32 cdb_pos{};

    u8 buf[512]{};
    u32 buf_pos{}, buf_len{};
    u32 xfer_lba{}, xfer_left{};
    bool writing{};
    // INTRQ: asserted when a command or data phase completes, and held until the host reads the
    // status register. The machine's PIC is edge-triggered.
    bool irq{};
    bool irq_taken{};
    void set_irq() { irq = true; irq_taken = false; }
    bool consume_irq() { if (!irq || irq_taken) return false; irq_taken = true; return true; }
    bool pending_next{};
    bool rotating_timing{};
    disk_timing media_timing{};
    u32 xfer_total{}, xfer_index{};

    void reset() {
        features = error = sec_count = lba0 = lba1 = lba2 = drvhead = devctl = 0;
        status = 0x50; // DRDY | DSC
        buf_pos = buf_len = xfer_left = xfer_total = xfer_index = 0;
        writing = false; irq = false; irq_taken = false; pending_next = false;
        media_timing.reset((resident ? resident->size() : image_size) / 512);
        srst_held = post_reset = false;
        dma_pending = false; dma_position = 0; dma_data.clear(); transfer_mode = 0; drop_late();
        pkt_data.clear(); pkt_pos = pkt_chunk_end = 0; cdb_phase = false; cdb_pos = 0;
        if (cd_present()) atapi_signature(); // a reset leaves an ATAPI device showing its signature
    }

    [[nodiscard]] bool present() const {
        return (resident && resident->size()) || (image && image_size) || (read_at && image_size);
    }

    [[nodiscard]] bool selected() const { return !dev1(); }
    [[nodiscard]] bool dev1() const { return endpoint == endpoint_kind::packet || (endpoint == endpoint_kind::channel && (drvhead & 0x10)); }
    [[nodiscard]] bool cd_present() const { return cd && (endpoint == endpoint_kind::packet || cd->present()); }

    // A soft reset, device control bit 2 held then released, makes both devices place a signature
    // in the task file: 01 01 00 00 for a disk, 01 01 14 EB for ATAPI. A host identifies what is
    // attached by reading it back after selecting each device, so the signature has to survive
    // until the next command, and it is per-device, even though the registers are shared.
    void write_devctl(u8 val);
    void soft_reset();
    void load_signature();
    bool srst_held{};
    bool post_reset{};

    void build_identify_packet();
    void atapi_signature(); // the 14 EB signature a host looks for on an ATAPI device
    void atapi_start_packet();
    void atapi_run_cdb();
    void atapi_next_chunk();
    u16 atapi_read16();
    void atapi_write16(u16 v);

    [[nodiscard]] u32 cur_lba() const {
        if (drvhead & 0x40) // LBA mode
            return ((drvhead & 0x0F) << 24) | (lba2 << 16) | (lba1 << 8) | lba0;
        u32 c = (lba2 << 8) | lba1, h = drvhead & 0x0F, s = lba0; // CHS
        return (c * heads + h) * spt + (s - 1);
    }

    bool activity{};

    void load_buf_from(u32 lba) {
        activity = true;
        const u64 off = static_cast<u64>(lba) * 512;
        if (resident) { if (!resident->read(off, buf)) std::fill(std::begin(buf), std::end(buf), 0); }
        else if (read_at) {
            if (off + 512 > image_size || !read_at(io_context, off, buf, 512)) std::fill(std::begin(buf), std::end(buf), 0);
        } else for (u32 i = 0; i < 512; i++) buf[i] = (present() && off + i < image_size) ? image[off + i] : 0;
        buf_pos = 0; buf_len = 512;
    }

    void store_buf_to(u32 lba) {
        activity = true;
        const u64 off = static_cast<u64>(lba) * 512;
        if (!present()) return;
        if (resident) {
            (void)resident->write(off, buf);
            return;
        }
        if (read_at) {
            if (write_at && off + 512 <= image_size) (void)write_at(io_context, off, buf, 512);
            return;
        }
        for (u32 i = 0; i < 512; i++)
            if (off + i < image_size) image[off + i] = buf[i];
    }

    void build_identify(); // the 512-byte IDENTIFY block

    // 16-bit PIO data register (port 0x1F0). The host reads/writes words; a sector is 256 words.
    [[nodiscard]] bool data_ready() const {
        if (dev1()) return (status & 0x08) != 0;
        return (status & 0x08) && buf_pos < buf_len; // DRQ
    }

    u16 read_data16() {
        if (dma_pending || !(status & 8) || (status & 0x80)) return 0xffff;
        if (dev1() && cd_present() && !pkt_data.empty()) return atapi_read16();
        if (buf_pos + 1 >= buf_len) return 0xFFFF;
        u16 v = buf[buf_pos] | (buf[buf_pos + 1] << 8);
        buf_pos += 2;
        if (buf_pos >= buf_len) { // sector consumed: real drives drop DRQ and go BSY while
            // then raise DRQ + INTRQ. The BIOS's per-sector loop WAITS to see that gap.
            if (xfer_left > 1) {
                xfer_left--; xfer_lba++; xfer_index++;
                status = 0xD0; pending_next = true;
            } // BSY|DRDY|DSC
            else { status &= ~0x08; xfer_left = 0; } // clear DRQ
        }
        return v;
    }

    void write_data16(u16 v) {
        if (dma_pending || !(status & 8) || (status & 0x80)) return;
        if (dev1() && cd_present() && cdb_phase) { atapi_write16(v); return; }
        if (!writing) return;
        if (buf_pos + 1 < buf_len) { buf[buf_pos] = v & 0xFF; buf[buf_pos + 1] = v >> 8; buf_pos += 2; }
        if (buf_pos >= buf_len) {
            if (rotating_timing) {
                store_buf_to(xfer_lba);
                --xfer_left;
                ++xfer_index;
                if (xfer_left) {
                    ++xfer_lba;
                    buf_pos = 0;
                    status = 0x58;
                } else {
                    status = 0x50;
                    writing = false;
                }
                set_irq();
                return;
            }
            store_buf_to(xfer_lba);
            if (xfer_left > 1) {
                xfer_left--; xfer_lba++; xfer_index++;
                status = 0xD0; pending_next = true;
            }
            else { status &= ~0x08; writing = false; set_irq(); }
        }
    }

    void next_sector_ready() {
#if defined(PC_IRQ_CENSUS)
        ++stat_sector_phases;
#endif
        if (!pending_next) return;
        pending_next = false;
        if (rotating_timing && writing) {
            // There is no initial interrupt for this host-to-device PIO phase.
            buf_pos = 0;
            status = 0x58;
            return;
        }
        if (writing) buf_pos = 0;
        else load_buf_from(xfer_lba);
        status = 0x58; // DRDY | DSC | DRQ
        set_irq();
    }

    u8 read_reg(u8 idx); // idx 0..7 within 0x1F0
    void write_reg(u8 idx, u8 val);
};

} // namespace ATA
