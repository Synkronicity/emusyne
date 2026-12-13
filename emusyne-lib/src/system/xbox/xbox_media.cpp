#include "xbox_bus.h"
#include "xbox_titles.h"
#include "xbox_new_machine.h"
#include "helpers/fatx/fatx.h"
#include "helpers/stall_watch.h"
#include "helpers/machine_nvram.h"
#include "helpers/ram_write_log.h"
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <ctime>

namespace XBOX {
namespace {
// A read into a read-only page would fail, EFAULT, rather than fault.
u8 *landing(core &board, u8 *out, u64 bytes) {
    const u8 *ram = board.ram_data();
    if (out < ram || out >= ram + core::ram_size || bytes > static_cast<u64>(ram + core::ram_size - out)) return out;
    return board.host_ram_data() + (out - ram);
}

bool read_disc_image(void *opaque, u64 offset, u8 *out, u64 bytes) {
    auto &board = *static_cast<core *>(opaque);
    struct request { const disc_reader *reader; u64 offset; u8 *out; u64 bytes; bool ok; };
    request r{&board.ata.disc_rd, offset, landing(board, out, bytes), bytes, false};
    const auto read = [](void *context) {
        auto &q = *static_cast<request *>(context);
        q.ok = q.reader->read_bytes(q.reader->ctx, q.offset, q.out, q.bytes);
        return 0;
    };
    if (board.host_call) board.host_call(read, &r);
    else read(&r);
    jsm::g_ram_write_log.note(out, bytes);
    return r.ok;
}

struct disk_request { const disc_reader *reader; u64 offset; u8 *out; const u8 *in; u64 bytes; bool ok; };
bool disk_call(core &board, disk_request &r) {
    u8 *const out = r.out;
    if (out) r.out = landing(board, out, r.bytes);
    const auto run = [](void *context) {
        auto &q = *static_cast<disk_request *>(context);
        const disc_reader &d = *q.reader;
        q.ok = q.out ? d.read_bytes(d.ctx, q.offset, q.out, q.bytes) :
             q.in ? d.write_bytes(d.ctx, q.offset, q.in, q.bytes) : !d.flush || d.flush(d.ctx);
        return 0;
    };
    if (board.host_call) board.host_call(run, &r);
    else run(&r);
    if (out) jsm::g_ram_write_log.note(out, r.bytes);
    return r.ok;
}

bool read_hdd_image(void *opaque, u64 offset, u8 *out, u64 bytes) {
    auto &board = *static_cast<core *>(opaque);
    const jsm::stall::scope timed("hard disk read (lba, blocks)", (offset / 512) << 20 | ((bytes / 512) & 0xfffff));
    disk_request r{&board.ata.hdd_rd, offset, out, nullptr, bytes, false};
    return disk_call(board, r);
}

bool write_hdd_image(void *opaque, u64 offset, const u8 *in, u64 bytes) {
    auto &board = *static_cast<core *>(opaque);
    const jsm::stall::scope timed("hard disk write (lba, blocks)", (offset / 512) << 20 | ((bytes / 512) & 0xfffff));
    disk_request r{&board.ata.hdd_rd, offset, nullptr, in, bytes, false};
    return disk_call(board, r);
}

bool flush_hdd_image(void *opaque) {
    auto &board = *static_cast<core *>(opaque);
    const jsm::stall::scope timed("hard disk flush", 0);
    disk_request r{&board.ata.hdd_rd, 0, nullptr, nullptr, 0, false};
    return disk_call(board, r);
}

// On the dynamic clock a drive that is not instant answers when the host has: the machine runs on meanwhile.
bool answers_late(const core &board, const disc_reader &reader) {
    return reader.start && board.dynamic.enabled && board.drive_timing_mode != core::drive_timing::instant;
}

disc_answers late_call(core &board, const disc_reader &reader, u64 offset, u8 *out, u64 bytes, bool take) {
    struct request { const disc_reader *reader; u64 offset; u8 *out; u64 bytes; bool take; disc_answers answer; };
    request r{&reader, offset, out, bytes, take, DA_failed};
    const auto run = [](void *context) {
        auto &q = *static_cast<request *>(context);
        q.answer = q.take ? q.reader->take(q.reader->ctx, q.out, q.bytes) : q.reader->start(q.reader->ctx, q.offset, q.out, q.bytes);
        return 0;
    };
    if (board.host_call) board.host_call(run, &r);
    else run(&r);
    if (out && r.answer == DA_done) jsm::g_ram_write_log.note(out, bytes);
    return r.answer;
}

disc_answers start_hdd_image(void *opaque, u64 offset, u8 *out, u64 bytes) {
    auto &board = *static_cast<core *>(opaque);
    if (!answers_late(board, board.ata.hdd_rd))
        return (bytes ? read_hdd_image(opaque, offset, out, bytes) : flush_hdd_image(opaque)) ? DA_done : DA_failed;
    const jsm::stall::scope timed("hard disk start (lba, blocks)", (offset / 512) << 20 | ((bytes / 512) & 0xfffff));
    const disc_answers answer = late_call(board, board.ata.hdd_rd, offset, out, bytes, false);
    if (answer == DA_started) board.watch_late_disk();
    return answer;
}

disc_answers take_hdd_image(void *opaque, u8 *out, u64 bytes) {
    auto &board = *static_cast<core *>(opaque);
    return late_call(board, board.ata.hdd_rd, 0, out, bytes, true);
}

disc_answers start_hdd_write(void *opaque, u64 offset, const u8 *in, u64 bytes) {
    auto &board = *static_cast<core *>(opaque);
    const disc_reader &reader = board.ata.hdd_rd;
    if (!reader.start_write || !answers_late(board, reader)) return write_hdd_image(opaque, offset, in, bytes) ? DA_done : DA_failed;
    const jsm::stall::scope timed("hard disk write start (lba, blocks)", (offset / 512) << 20 | ((bytes / 512) & 0xfffff));
    struct request { const disc_reader *reader; u64 offset; const u8 *in; u64 bytes; disc_answers answer; };
    request r{&reader, offset, in, bytes, DA_failed};
    const auto run = [](void *context) {
        auto &q = *static_cast<request *>(context);
        q.answer = q.reader->start_write(q.reader->ctx, q.offset, q.in, q.bytes);
        return 0;
    };
    if (board.host_call) board.host_call(run, &r);
    else run(&r);
    if (r.answer == DA_started) board.watch_late_disk();
    return r.answer;
}

void drop_hdd_image(void *opaque) {
    auto &board = *static_cast<core *>(opaque);
    if (!board.ata.hdd_rd.drop) return;
    const auto run = [](void *context) {
        const disc_reader &reader = static_cast<core *>(context)->ata.hdd_rd;
        reader.drop(reader.ctx);
        return 0;
    };
    if (board.host_call) board.host_call(run, &board);
    else run(&board);
}

disc_answers start_disc_image(void *opaque, u64 offset, u8 *out, u64 bytes) {
    auto &board = *static_cast<core *>(opaque);
    if (!answers_late(board, board.ata.disc_rd)) return read_disc_image(opaque, offset, out, bytes) ? DA_done : DA_failed;
    const jsm::stall::scope timed("disc start (lba, blocks)", (offset / 2048) << 20 | ((bytes / 2048) & 0xfffff));
    const disc_answers answer = late_call(board, board.ata.disc_rd, offset, out, bytes, false);
    if (answer == DA_started) board.watch_late_disk();
    return answer;
}

disc_answers take_disc_image(void *opaque, u8 *out, u64 bytes) {
    auto &board = *static_cast<core *>(opaque);
    return late_call(board, board.ata.disc_rd, 0, out, bytes, true);
}
}

void core::setup_media() {
    auto &pio = pios.optical_drive;
    pio.init(HID_DISC_DRIVE, true, true, true, false);
    // The SMC's tray: a disc goes in or out while it is open, and the kernel learns of each move.
    pio.disc_drive.mechanism = DDM_tray;
    pio.disc_drive.open_drive = [](jsm_system *system) { static_cast<core *>(system)->move_tray(true); };
    pio.disc_drive.close_drive = [](jsm_system *system) { static_cast<core *>(system)->move_tray(false); };
    pio.disc_drive.insert_disc = [](jsm_system *system, physical_io_device &device, multi_file_set &files) {
        auto &board = *static_cast<core *>(system);
        device.disc_drive.media_present = false;
        if (files.files.size() != 1) {
            std::fprintf(stderr, "Xbox DVD: expected one disc image\n");
            return;
        }
        const auto &file = files.files[0];
        std::string error;
        const bool audio = !files.disc_toc.empty() && std::all_of(files.disc_toc.begin(), files.disc_toc.end(), [](const cd_track_desc &t) {
            return t.mode == 0 && t.stored_sector_size == 2352;
        });
        if (audio && files.disc_rd.read_bytes) {
            // An audio CD: its tracks from LBA 0 (FAD 150), back to back, each stored where it plays (the reader's
            // offset is LBA * 2352). An image with pregaps or gaps between its tracks is not taken.
            std::vector<SCSI::device::audio_track> tracks;
            u32 at = 0;
            for (const cd_track_desc &t : files.disc_toc) {
                if (t.disc_fad != at + 150 || t.idx0_file_lba != at || t.idx1_file_lba != at) {
                    std::fprintf(stderr, "Xbox DVD: an audio CD image with pregaps or gaps between its tracks is not read; a folder of songs is\n");
                    return;
                }
                tracks.push_back({at, t.data_frames});
                at += t.data_frames;
            }
            if (!board.ata.attach_audio_cd(std::move(tracks), files.disc_rd, files.disc_source, &read_disc_image, &board, error)) {
                std::fprintf(stderr, "Xbox DVD: %s\n", error.c_str());
                return;
            }
            board.set_disc_title({});
            std::fprintf(stderr, "[xbox] an audio CD in the drive: %zu tracks\n", files.disc_toc.size());
        } else if (files.disc_rd.read_bytes) {
            if (files.disc_toc.size() != 1 || files.disc_toc[0].stored_sector_size != 2048) {
                std::fprintf(stderr, "Xbox DVD: expected one 2048-byte data track\n");
                return;
            }
            const disc_reader reader = files.disc_rd;
            if (!board.ata.attach_disc(reader, files.disc_source, &read_disc_image, &start_disc_image, &take_disc_image,
                                       &board, error)) {
                std::fprintf(stderr, "Xbox DVD: %s\n", error.c_str());
                return;
            }
            const partition_reader read = [&](u64 at, void *out, u64 bytes) {
                return reader.read_bytes(reader.ctx, at, static_cast<u8 *>(out), bytes);
            };
            title_info title = read_disc_title(read, reader.bytes);
            board.prepare_user_patches(read, reader.bytes, title);
            board.set_disc_title(title);
        } else if (file.reference_only) {
            std::fprintf(stderr, "Xbox DVD: the frontend gave no reader for the disc image\n");
            return;
        } else {
            if (!file.buf.ptr || !file.buf.size || file.buf.size % 2048) {
                std::fprintf(stderr, "Xbox DVD: expected an ISO of whole 2048-byte sectors\n");
                return;
            }
            const auto *begin = static_cast<const u8 *>(file.buf.ptr);
            title_info title = read_disc_title(begin, file.buf.size);
            const u64 size = file.buf.size;
            board.prepare_user_patches([&](u64 at, void *out, u64 bytes) {
                if (at > size || bytes > size - at) return false;
                std::memcpy(out, begin + at, bytes);
                return true;
            }, size, title);
            if (!board.ata.mount_disc(std::vector<u8>(begin, begin + file.buf.size), error)) {
                std::fprintf(stderr, "Xbox DVD: %s\n", error.c_str());
                return;
            }
            board.set_disc_title(title);
        }
        device.disc_drive.media_present = true;
        if (board.media_inserted) board.media_inserted(board);
    };
    pio.disc_drive.remove_disc = [](jsm_system *system) {
        auto &board = *static_cast<core *>(system);
        board.ata.unmount_disc();
        board.pios.optical_drive.disc_drive.media_present = false;
        title_info none;
        board.prepare_user_patches([](u64, void *, u64) { return false; }, 0, none);
        board.set_disc_title(none);
    };
    auto &disk = pios.hard_disk;
    disk.init(HID_DISC_DRIVE, true, true, true, false);
    disk.disc_drive.mechanism = DDM_generic_attach;
    disk.disc_drive.insert_disc = [](jsm_system *system, physical_io_device &device, multi_file_set &files) {
        auto &board = *static_cast<core *>(system);
        device.disc_drive.media_present = false;
        if (files.files.size() != 1) {
            std::fprintf(stderr, "Xbox hard disk: expected one machine\n");
            return;
        }
        const auto &file = files.files[0];
        std::string error;
        if (!file.reference_only || !files.disc_rd.read_bytes || !files.disc_rd.write_bytes) {
            std::fprintf(stderr, "Xbox hard disk: the frontend gave no reader for the machine's disk\n");
            return;
        }
        {
            fatx::reader_io io(files.disc_rd);
            std::string note;
            refresh_stand_in_dashboard(io, std::time(nullptr), note);
            if (!note.empty()) std::fprintf(stderr, "[xbox] hard disk: %s\n", note.c_str());
        }
        if (!board.ata.attach_hdd_reader(files.disc_rd, files.disc_source, &read_hdd_image, &write_hdd_image,
                                        &flush_hdd_image, &start_hdd_image, &take_hdd_image, &start_hdd_write,
                                        &drop_hdd_image, &board, error)) {
            std::fprintf(stderr, "Xbox hard disk: %s\n", error.c_str());
            return;
        }
        if (files.nvram && files.nvram_bytes >= machine_nvram::file_bytes) {
            board.nvram_record = files.nvram;
            board.bind_machine_nvram();
        } else std::fprintf(stderr, "Xbox machine: its EEPROM and CMOS last until the machine closes\n");
        device.disc_drive.media_present = true;
        if (board.media_inserted) board.media_inserted(board);
    };
    disk.disc_drive.remove_disc = [](jsm_system *system) {
        auto &board = *static_cast<core *>(system);
        board.release_machine_nvram();
        board.ata.unmount_hdd();
        board.pios.hard_disk.disc_drive.media_present = false;
    };
}

void core::raise_smc_interrupt(u8 reasons) {
    smbus.smc.interrupt_reasons |= reasons;
    acpi.latch_event(0x0002);
}

void core::move_tray(bool open) {
    if (smbus.smc.tray_open == open) return;
    smbus.smc.tray_open = open;
    ata.optical.tray_open = open;
    pios.optical_drive.disc_drive.door_open = open;
    if (!open) ata.optical.media_changed = true;
    if (!master_cycles) return;
    if (!open) optical_ready_at = now() + optical_spin_up_ticks;
    smbus.smc.tray_moved(open);
    raise_smc_interrupt(open ? SMC::core::reason_tray_opening : SMC::core::reason_tray_closed);
}
} // namespace XBOX
