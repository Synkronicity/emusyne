#include <cstdio>
#include <cstdlib>
#include <cstring>
#include "ata.h"
#include "helpers/report_unmodelled.h"

namespace ATA {

static void put_str(u8 *dst, const char *s, i32 len) { // ATA byte-swapped ASCII field
    for (i32 i = 0; i < len; i++) {
        char c = *s ? *s++ : ' ';
        dst[i ^ 1] = c;
    }
}

void core::build_identify() {
    memset(buf, 0, 512);
    u16 *w = reinterpret_cast<u16 *>(buf);
    w[0] = 0x0040; // fixed disk
    w[1] = cyls;
    w[3] = heads;
    w[5] = 512; // bytes per sector (obsolete field, but Bochs BIOS still reads
    w[6] = spt;
    put_str(buf + 20, identity_serial, 20); // serial (word 10-19)
    put_str(buf + 46, identity_firmware, 8); // firmware (word 23-26)
    put_str(buf + 54, identity_model, 40); // model (word 27-46)
    w[47] = 0x8001; // max sectors per multiple = 1
    w[49] = 0x0200 | (dma_supported ? 0x100 : 0); // LBA supported
    const u32 geometry_total = cyls * heads * spt;
    const u64 backing_total = image_size / 512;
    const u32 lba_total = backing_total > 0xFFFF'FFFF ? 0xFFFF'FFFF
                                                     : static_cast<u32>(backing_total);
    w[54] = cyls; w[55] = heads; w[56] = spt;
    w[57] = geometry_total & 0xFFFF;
    w[58] = geometry_total >> 16;
    w[60] = lba_total & 0xFFFF;
    w[61] = lba_total >> 16;
    if (dma_supported) {
        w[53] |= 6; w[63] = 7; w[64] = 3; w[88] = 7;
        if ((transfer_mode & 0xf8) == 0x20) w[63] |= static_cast<u16>(1) << (8 + (transfer_mode & 7));
        if ((transfer_mode & 0xf8) == 0x40) w[88] |= static_cast<u16>(1) << (8 + (transfer_mode & 7));
    }
    buf_pos = 0; buf_len = 512;
}


// Interrupt reason, reported in the sector-count register: bit0 C/D (1 = command packet),
// bit1 I/O (1 = to the host). Command packet = 1, data-to-host = 2, completion = 3.
static constexpr u8 IR_CD = 0x01, IR_IO = 0x02;

void core::atapi_signature() {
    sec_count = 1;
    lba0 = 1;
    lba1 = 0x14; // the ATAPI signature a host probes for
    lba2 = 0xEB;
}

void core::write_devctl(u8 val) {
    const bool srst = (val & 0x04) != 0;
    if (srst && !srst_held) {
        // Reset asserted: the drive goes busy and abandons whatever it was doing.
        srst_held = true;
        dma_pending = false; dma_position = 0; dma_data.clear(); drop_late();
        status = 0x80; // BSY
        buf_pos = buf_len = xfer_left = xfer_total = xfer_index = 0;
        writing = false;
        pending_next = false;
        pkt_data.clear();
        pkt_pos = pkt_chunk_end = 0;
        cdb_phase = false;
        cdb_pos = 0;
        irq = false;
        irq_taken = false;
    } else if (!srst && srst_held) {
        srst_held = false;
        soft_reset();
    }
    devctl = val;
}

void core::soft_reset() {
#if defined(PC_IRQ_CENSUS)
    ++stat_soft_resets;
#endif
    dma_pending = false; dma_position = 0; dma_data.clear(); transfer_mode = 0; drop_late();
    status = 0x50; // DRDY | DSC
    error = 0x01; // "device passed"
    pkt_data.clear();
    pkt_pos = pkt_chunk_end = 0;
    cdb_phase = false;
    cdb_pos = 0;
    buf_pos = buf_len = xfer_left = xfer_total = xfer_index = 0;
    writing = false;
    irq = false;
    irq_taken = false;
    pending_next = false;
    post_reset = true;
    load_signature();
}

void core::load_signature() {
    if (dev1()) {
        if (cd_present()) { atapi_signature(); status = 0x50; } // 01 01 14 EB
        else { sec_count = 1; lba0 = 1; lba1 = 0; lba2 = 0; }
        return;
    }
    sec_count = 1; lba0 = 1; lba1 = 0; lba2 = 0; // a disk answers 01 01 00 00
    status = present() ? 0x50 : 0x00;
}

void core::build_identify_packet() {
    memset(buf, 0, 512);
    u16 *w = reinterpret_cast<u16 *>(buf);
    w[0] = 0x8580; // ATAPI, device type 5 (CD-ROM), removable
    put_str(buf + 20, "EMU00000000000000000", 20);
    put_str(buf + 46, "1.0     ", 8);
    put_str(buf + 54, "EMUSYNE CD-ROM                          ", 40);
    w[49] = 0x0200 | (dma_supported ? 0x100 : 0); // LBA supported
    w[53] = 0x0002; // words 64-70 valid
    w[64] = 0x0003; // PIO modes 3 and 4
    if (dma_supported) {
        w[53] |= 6; w[63] = 7; w[64] = 3; w[88] = 7;
        if ((transfer_mode & 0xf8) == 0x20) w[63] |= static_cast<u16>(1) << (8 + (transfer_mode & 7));
        if ((transfer_mode & 0xf8) == 0x40) w[88] |= static_cast<u16>(1) << (8 + (transfer_mode & 7));
    }
    buf_pos = 0; buf_len = 512;
}

void core::atapi_start_packet() {
    cdb_phase = true;
    cdb_pos = 0;
    pkt_data.clear();
    pkt_pos = pkt_chunk_end = 0;
    error = 0;
    sec_count = IR_CD; // expecting the command packet
    status = 0x58; // DRDY | DSC | DRQ, no interrupt for the command phase
}

void core::atapi_write16(u16 v) {
    if (cdb_pos < sizeof cdb) cdb[cdb_pos++] = static_cast<u8>(v & 0xFF);
    if (cdb_pos < sizeof cdb) cdb[cdb_pos++] = static_cast<u8>(v >> 8);
    if (cdb_pos < sizeof cdb) return;
    cdb_phase = false;
    atapi_run_cdb();
}

void core::atapi_run_cdb() {
    const std::vector<u8> data_out;
    std::vector<u8> &data_in = cdb_in;
    const u8 st = cd->command(cdb, static_cast<u32>(sizeof cdb), data_in, data_out);
    if (st == SCSI::device::status_late) {
        late = late_kinds::packet;
        late_begun();
        status = 0xD0; // BSY | DRDY | DSC
        return;
    }
    if (trace_packets) {
        fprintf(stderr, "[ATAPI] cdb");
        for (u8 byte : cdb) fprintf(stderr, " %02x", byte);
        fprintf(stderr, " -> st=%02x sense=%02x/%02x/%02x in=%zu\n", st, cd->sense_key, cd->sense_asc, cd->sense_ascq,
                data_in.size());
    }
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
    if (getenv("PC_ATAPI_TRACE")) {
        fprintf(stderr, "[ATAPI] cdb");
        for (u8 byte : cdb) fprintf(stderr, " %02x", byte);
        fprintf(stderr, " -> st=%02x sense=%02x/%02x/%02x in=%zu limit=%u\n",
                st, cd->sense_key, cd->sense_asc, cd->sense_ascq, data_in.size(),
                static_cast<u32>((lba2 << 8) | lba1));
    }
#endif
    finish_packet(st);
}

void core::finish_packet(u8 st) {
    late = late_kinds::none;
    std::vector<u8> &data_in = cdb_in;
    // A read the drive could not answer: told (the guest sees a read error; a game may call its disc
    // unreadable).
    if (st != 0 && (cdb[0] == 0x28 || cdb[0] == 0xa8 || cdb[0] == 0xbe)) {
        static u32 told = 0;
        if (++told <= 40)
            std::fprintf(stderr, "[ATAPI] a read failed: cdb %02x, block %u, sense %02x/%02x/%02x\n", cdb[0],
                         static_cast<u32>(cdb[2]) << 24 | cdb[3] << 16 | cdb[4] << 8 | cdb[5], cd->sense_key, cd->sense_asc, cd->sense_ascq);
    }
    if (st != 0) { // CHECK CONDITION: the sense key rides in the top nibble of the error register
        error = static_cast<u8>((cd->sense_key << 4) | 0x04);
        status = 0x51; // DRDY | ERR
        sec_count = IR_CD | IR_IO;
        pkt_data.clear();
        set_irq();
        return;
    }
    if (data_in.empty()) {
        status = 0x50;
        sec_count = IR_CD | IR_IO;
        set_irq();
        return;
    }
    if (dma_supported && (features & 1)) {
        dma_data.swap(data_in); dma_position = 0; dma_pending = dma_to_host = true;
        sec_count = IR_IO; status = 0x58; return;
    }
    pkt_data.swap(data_in);
    pkt_pos = 0;
    atapi_next_chunk();
}

// A packet transfer is delivered in slices no larger than the host's byte-count limit, each one
// announced in the cylinder registers and its own interrupt.
void core::atapi_next_chunk() {
    if (pkt_pos >= pkt_data.size()) {
        pkt_data.clear();
        pkt_pos = pkt_chunk_end = 0;
        status = 0x50;
        sec_count = IR_CD | IR_IO;
        set_irq();
        return;
    }
    u32 limit = static_cast<u32>((lba2 << 8) | lba1);
    if (limit == 0) limit = 0xFFFE;
    if (limit & 1) limit--; // the host reads words
    u32 left = static_cast<u32>(pkt_data.size()) - pkt_pos;
    u32 n = left < limit ? left : limit;
    pkt_chunk_end = pkt_pos + n;
    lba1 = static_cast<u8>(n & 0xFF);
    lba2 = static_cast<u8>(n >> 8);
    sec_count = IR_IO; // data, to the host
    status = 0x58; // DRDY | DSC | DRQ
    set_irq();
}

u16 core::atapi_read16() {
    if (pkt_pos >= pkt_chunk_end) return 0xFFFF;
    u16 v = pkt_data[pkt_pos];
    if (pkt_pos + 1 < pkt_data.size()) v |= static_cast<u16>(pkt_data[pkt_pos + 1]) << 8;
    pkt_pos += 2;
    if (pkt_pos >= pkt_chunk_end) atapi_next_chunk();
    return v;
}

u8 core::read_reg(u8 idx) {
    if ((status & 0x80) && idx >= 1 && idx <= 6) return status;
    switch (idx) {
        case 1: return error;
        case 2: return sec_count;
        case 3: return lba0;
        case 4: return lba1;
        case 5: return lba2;
        case 6: return drvhead | 0xA0;
        case 7:
            irq = false;
            if (dev1() && !cd_present()) return 0x00; // nothing there: status floats low
            return status; // reading status clears the pending IRQ
        default: return 0xFF;
    }
}

void core::write_reg(u8 idx, u8 val) {
    if (idx >= 1 && idx <= 5) post_reset = false;
    switch (idx) {
        case 1: features = val; return;
        case 2: sec_count = val; return;
        case 3: lba0 = val; return;
        case 4: lba1 = val; return;
        case 5: lba2 = val; return;
        case 6: {
            const bool was_dev1 = dev1();
            drvhead = val;
            if (endpoint != endpoint_kind::channel) return;
            // Selecting the OTHER device right after a reset is how a host reads that device's
            // signature; each device answers with its own.
            if (post_reset && was_dev1 != dev1()) { load_signature(); return; }
            // Each device has its own task file; selecting one is what makes its registers visible.
            // A host identifies an ATAPI device by selecting it and reading the 14 EB signature.
            if ((val & 0x10) && !was_dev1 && cd_present() && !cdb_phase && pkt_data.empty())
                atapi_signature();
            return;
        }
        case 7: { // command
            post_reset = false;
            irq = irq_taken = false;
            dma_pending = false; dma_position = 0; dma_data.clear(); drop_late();
            writing = pending_next = false; buf_pos = buf_len = xfer_left = xfer_total = xfer_index = 0;
            pkt_data.clear(); pkt_pos = pkt_chunk_end = cdb_pos = 0; cdb_phase = false;
            error = 0;
            if (val == 0x90) { // EXECUTE DEVICE DIAGNOSTIC: respond even to absent drive
                soft_reset(); error = (dev1() ? cd_present() : present()) ? 0x01 : 0x00;
                status = (dev1() ? cd_present() : present()) ? 0x50 : 0x00; set_irq(); return;
            }
            if (val == 0xef && features == 3) {
                const bool pio = sec_count == 0 || sec_count == 1 || (sec_count >= 8 && sec_count <= 12);
                const bool dma = dma_supported &&
                    ((sec_count >= 0x20 && sec_count <= 0x22) ||
                     (sec_count >= 0x40 && sec_count <= 0x42));
                if ((dev1() ? cd_present() : present()) && (pio || dma)) {
                    transfer_mode = sec_count; status = 0x50; set_irq(); return;
                }
            }
            if (dev1()) {
                if (!cd_present()) { status = 0x00; return; }
                switch (val) {
                    case 0xA0: atapi_start_packet(); return; // PACKET
                    case 0xA1: // IDENTIFY PACKET DEVICE
                        build_identify_packet();
                        status = 0x58;
                        set_irq();
                        return;
                    case 0x08: // DEVICE RESET
                        atapi_signature();
                        status = 0x50;
                        error = 0x01;
                        return;
                    case 0xEC: // IDENTIFY: aborts, and the
                        atapi_signature(); // signature says why
                        status = 0x51;
                        error = 0x04;
                        set_irq();
                        return;
                    default:
                        report_unmodelled("ATA", "a packet device's ATA command not modelled: aborted (ABRT)", val);
                        status = 0x51; error = 0x04; set_irq();
                        return;
                }
            }
            if (!selected() || !present()) { status = 0x41; error = 0x04; set_irq(); return; } // ABRT
            switch (val) {
                case 0xc8: case 0xc9: case 0xca: case 0xcb: { // READ/WRITE DMA
                    // The host's bus-master controller moves the data.
                    if (!dma_supported) { status = 0x51; error = 4; set_irq(); return; }
                    xfer_lba = cur_lba(); xfer_left = sec_count ? sec_count : 256;
                    if ((!(drvhead & 0x40) && (!lba0 || lba0 > spt || (drvhead & 15) >= heads)) ||
                       static_cast<u64>(xfer_lba) + xfer_left > image_size / 512) {
                        xfer_left = 0; status = 0x51; error = 0x10; set_irq(); return;
                    }
                    dma_to_host = !(val & 2); dma_data.resize(static_cast<size_t>(xfer_left) * 512); dma_position = 0;
                    const u64 offset = static_cast<u64>(xfer_lba) * 512;
                    if (dma_to_host) {
                        if (resident) {
                            if (!resident->read(offset, dma_data)) { status = 0x51; error = 0x40; set_irq(); return; }
                        } else if (read_at) {
                            finish_read(start_at ? start_at(io_context, offset, dma_data.data(), dma_data.size()) :
                                        read_at(io_context, offset, dma_data.data(), dma_data.size()) ? DA_done : DA_failed);
                            return;
                        } else std::memcpy(dma_data.data(), image + offset, dma_data.size());
                    }
                    dma_pending = true; status = 0x58; return;
                }
                case 0xEC: // IDENTIFY
                    build_identify();
                    status = 0x58; // DRDY|DSC|DRQ
                    set_irq();
                    return;
                case 0x20: case 0x21: { // READ SECTORS (w/ or w/o retry)
                    xfer_lba = cur_lba();
                    xfer_left = sec_count ? sec_count : 256;
                    xfer_total = xfer_left;
                    if ((!(drvhead & 0x40) && (!lba0 || lba0 > spt || (drvhead & 15) >= heads)) ||
                       static_cast<u64>(xfer_lba) + xfer_left > image_size / 512) {
                        xfer_left = 0; status = 0x51; error = 0x10; set_irq(); return;
                    }
                    if (rotating_timing) {
                        status = 0xD0; // BSY
                        pending_next = true;
                        return;
                    }
                    load_buf_from(xfer_lba);
                    status = 0x58; // DRDY|DSC|DRQ
                    set_irq();
                    return;
                }
                case 0x30: case 0x31: { // WRITE SECTORS
                    xfer_lba = cur_lba();
                    xfer_left = sec_count ? sec_count : 256;
                    xfer_total = xfer_left;
                    if ((!(drvhead & 0x40) && (!lba0 || lba0 > spt || (drvhead & 15) >= heads)) ||
                       static_cast<u64>(xfer_lba) + xfer_left > image_size / 512) {
                        xfer_left = 0; status = 0x51; error = 0x10; set_irq(); return;
                    }
                    buf_pos = 0; buf_len = 512; writing = true;
                    if (rotating_timing) {
                        status = 0xD0;
                        pending_next = true;
                        return;
                    }
                    status = 0x58; // DRDY|DSC|DRQ, host feeds data; no IRQ until sector done
                    return;
                }
                case 0xE7: // FLUSH CACHE
                    if (!flush_at) { status = 0x51; error = 0x04; set_irq(); return; }
                    finish_flush(start_at ? start_at(io_context, 0, nullptr, 0) : flush_at(io_context) ? DA_done : DA_failed);
                    return;
                case 0x91: // INIT DEVICE PARAMETERS: heads (drvhead&0xF)+1, spt (sec_count)
                    heads = (drvhead & 0x0F) + 1;
                    spt = sec_count;
                    if (heads && spt) cyls = static_cast<u32>(image_size / 512 / (heads * spt));
                    status = 0x50; set_irq();
                    return;
                case 0x10: case 0x11: case 0x12: case 0x13: // RECALIBRATE (0x1x)
                case 0xC6: // SET MULTIPLE
                    status = 0x50; set_irq();
                    return;
                default:
                    report_unmodelled("ATA", "a disk command not modelled: aborted (ABRT)", val);
                    status = 0x51; error = 0x04; set_irq(); // ABRT unsupported command
                    return;
            }
        }
        default: return;
    }
}

void core::finish_read(disc_answers answer) {
    late = answer == DA_started ? late_kinds::read : late_kinds::none;
    late_begun();
    if (answer == DA_started) {
        status = 0xD0; // BSY | DRDY | DSC
        return;
    }
    if (answer == DA_failed) {
        static u32 told = 0;
        if (++told <= 40) std::fprintf(stderr, "[ATA] a DMA read failed on the host (the guest sees an uncorrectable read)\n");
        status = 0x51; error = 0x40; set_irq();
        return;
    }
    dma_pending = true; status = 0x58;
}

void core::finish_flush(disc_answers answer) {
    late = answer == DA_started ? late_kinds::flush : late_kinds::none;
    late_begun();
    if (answer == DA_started) {
        status = 0xD0;
        return;
    }
    status = answer == DA_failed ? 0x51 : 0x50;
    if (answer == DA_failed) error = 0x04;
    set_irq();
}

void core::late_report(const char *what) const {
    static const char *const kinds[] = {"none", "read", "write", "flush", "packet command"};
    static u32 told = 0;
    if (++told > 40) return;
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - late_since).count();
    std::fprintf(stderr, "[ATA] a %s %s, after %lld ms of host time%s\n", kinds[static_cast<u32>(late)], what, static_cast<long long>(ms),
                 late == late_kinds::packet ? " (its command's opcode in the next line)" : "");
    if (late == late_kinds::packet)
        std::fprintf(stderr, "[ATA]   cdb %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x\n", cdb[0], cdb[1], cdb[2], cdb[3], cdb[4], cdb[5],
                     cdb[6], cdb[7], cdb[8], cdb[9]);
}

bool core::take_late() {
    if (late == late_kinds::none) return false;
    // The host slow to answer (a guest's driver may time out and reset the drive meanwhile).
    const auto slow = [this] {
        if (std::chrono::steady_clock::now() - late_since > std::chrono::milliseconds(500)) late_report("took the host over half a second");
    };
    if (late == late_kinds::packet) {
        const u8 st = cd->take_read(cdb_in);
        if (st == SCSI::device::status_late) return false;
        slow();
        finish_packet(st);
        return true;
    }
    const bool read = late == late_kinds::read;
    const disc_answers answer = take_at(io_context, read ? dma_data.data() : nullptr, read ? dma_data.size() : 0);
    if (answer == DA_started) return false;
    slow();
    if (read) finish_read(answer);
    else if (late == late_kinds::write) finish_write(answer);
    else finish_flush(answer);
    return true;
}

void core::finish_dma() {
    if (!dma_pending || dma_position != dma_data.size()) return;
#if defined(PC_IRQ_CENSUS)
    ++stat_dma_commands;
#endif
    bool ok = true;
    disc_answers answer = DA_done;
    if (!dma_to_host) {
        const u64 offset = static_cast<u64>(xfer_lba) * 512;
        if (resident) ok = resident->write(offset, dma_data);
        else if (read_at && start_write_at)
            ok = (answer = start_write_at(io_context, offset, dma_data.data(), dma_data.size())) != DA_failed;
        else if (read_at) ok = write_at && write_at(io_context, offset, dma_data.data(), dma_data.size());
        else if (image && offset <= image_size && dma_data.size() <= image_size - offset)
            std::memcpy(image + offset, dma_data.data(), dma_data.size());
        else ok = false;
    }
    if (dev1()) sec_count = IR_CD | IR_IO;
    else { sec_count = 0; activity = true; xfer_left = 0; }
    dma_pending = false; dma_data.clear(); dma_position = 0;
    finish_write(ok ? answer : DA_failed);
}

void core::finish_write(disc_answers answer) {
    late = answer == DA_started ? late_kinds::write : late_kinds::none;
    late_begun();
    if (answer == DA_started) {
        status = 0xD0; // BSY | DRDY | DSC
        return;
    }
    status = answer == DA_done ? 0x50 : 0x51; error = answer == DA_done ? 0 : 0x40;
    set_irq();
}

} // namespace ATA
