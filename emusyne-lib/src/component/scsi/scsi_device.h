#pragma once

#include <cstdio>
#include <vector>

#include "helpers/int.h"
#include "helpers/cdrom_formats.h"
#include "helpers/disc_reader.h"
#include "helpers/resident_disk.h"

namespace SCSI {

// The bus phases, in the encoding the NCR chip reports in its status register's low bits:
// bit0 = I/O, bit1 = C/D, bit2 = MSG.
enum class phase : u8 {
    data_out = 0,
    data_in = 1,
    command = 2,
    status = 3,
    msg_out = 6,
    msg_in = 7,
    bus_free = 0xFF,
};

// The Mac: its CD-ROM extension only adopts drives whose INQUIRY and mode page 0x30 it recognizes;
// the Xbox's DVD-X2 drive reports its disc authentication in mode page 0x3E; the Xbox 360's drive
// answers READ DVD STRUCTURE for its game discs.
enum class personality : u8 { generic, apple, xbox, xbox360 };

struct device {
    ~device();

    bool open(const char *path, bool cdrom, u64 offset = 0, u64 length = 0);
    void attach_resident(storage::resident_disk &image, bool cdrom);
    void attach_mapped(const u8 *bytes, u64 size, bool cdrom);
    void attach_reader(bool (*read)(void *context, u64 offset, u8 *out, u64 bytes), void *context, u64 size, bool cdrom);
    bool open_disc(multi_file_set &mfs);
    void close() {
        if (fp) { fclose(fp); fp = nullptr; }
        disc.valid = false; resident = nullptr; mapped = nullptr; read_at = nullptr; read_context = nullptr;
        start_at = nullptr; take_at = nullptr;
        audio_tracks.clear();
        dvd_video = false;
        dvd_video_scrambled = false;
        dvd_video_regions = 0;
        file_offset = 0;
        size_bytes = 0;
        media_changed = true;
    }

    bool present() const {
        return fp != nullptr || disc.valid || (resident && resident->size()) || (mapped && size_bytes) ||
               (read_at && size_bytes);
    }

    // The Mac's boot path needs: TEST UNIT READY, INQUIRY, READ CAPACITY, READ(6), READ(10),
    // MODE SENSE, plus writes for a disk: the installer formats and copies onto it.
    u8 command(const u8 *cdb, u32 cdb_len, std::vector<u8> &data_in, const std::vector<u8> &data_out);
    // A read the reader has not finished: command() returns this, and take_read the status once it has.
    static constexpr u8 status_late = 0xff;
    u8 take_read(std::vector<u8> &data_in);

    u32 expected_out_bytes(const u8 *cdb, u32 cdb_len) const;

    storage::resident_disk *resident{};
    const u8 *mapped{};
    bool (*read_at)(void *context, u64 offset, u8 *out, u64 bytes){};
    disc_answers (*start_at)(void *context, u64 offset, u8 *out, u64 bytes){};
    disc_answers (*take_at)(void *context, u8 *out, u64 bytes){};
    void *read_context{};
    FILE *fp{};
    CDROM_DISC disc{};
    u64 file_offset{};
    u64 size_bytes{};
    u32 block_size{512}; // 2048 on a CD
    bool is_cdrom{};
    bool read_only{};
    personality ident{personality::generic};
    // An Xbox drive's disc without an Xbox game partition (a DVD-Video disc, decrypted): READ DVD STRUCTURE and
    // REPORT KEY answer for it.
    bool dvd_video{};
    // A DVD-Video disc whose VOB sectors are CSS-scrambled (their PES scrambling control is set), read once as the
    // disc goes in; and the regions its VIDEO_TS.IFO excludes (its region mask, a bit set per excluded region).
    bool dvd_video_scrambled{};
    u8 dvd_video_regions{};
    void classify_xbox_disc();
    void classify_dvd_video();

    // A unit attention is how a driver learns its cached capacity and directory are stale.
    bool media_changed{};
    bool tray_open{};
    // A drive still spinning up: a command that needs it reports NOT READY, LOGICAL UNIT IS IN
    // PROCESS OF BECOMING READY.
    bool becoming_ready{};

    // Sense data from the last failed command, returned by REQUEST SENSE.
    u8 sense_key{}, sense_asc{}, sense_ascq{};
    // An audio CD: its tracks of CD-DA sectors (2352 bytes), each from its first (an LBA, from 0), back to back;
    // read reads them (offset = LBA * 2352). A drive with none holds a data disc, or nothing.
    struct audio_track { u32 start, sectors; };
    std::vector<audio_track> audio_tracks;
    u32 audio_head{}; // the last sector read, which READ SUB-CHANNEL reports
    void attach_audio(std::vector<audio_track> tracks, bool (*read)(void *context, u64 offset, u8 *out, u64 bytes), void *context);
    u32 audio_leadout() const;

private:
    bool audio_command(const u8 *cdb, u32 cdb_len, std::vector<u8> &data_in, u8 &status);
    u32 audio_track_of(u32 lba) const;
    void audio_q(u32 lba, u8 *q) const;
    bool read_blocks(u64 lba, u32 count, std::vector<u8> &out);
    u8 read_command(u64 lba, u32 count, std::vector<u8> &out);
    bool write_blocks(u64 lba, u32 count, const std::vector<u8> &in);
    void set_sense(u8 key, u8 asc, u8 ascq) { sense_key = key; sense_asc = asc; sense_ascq = ascq; }
};

} // namespace SCSI
