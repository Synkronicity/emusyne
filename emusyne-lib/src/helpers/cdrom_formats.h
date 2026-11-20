//
// Created by . on 2/11/26.
//

#pragma once
#include <vector>

#include "helpers/int.h"
#include "helpers/buf.h"
#include "helpers/disc_reader.h"
#include "helpers/simplebuf.h"

/*
tracks    99 tracks per disk     (01h..99h) (usually only 01h on Data Disks)
index     99 indices per track   (01h..99h) (rarely used, usually always 01h)
minutes   74 minutes per disk    (00h..73h) (or more, with some restrictions)
seconds   60 seconds per minute  (00h..59h)
sectors   75 sectors per second  (00h..74h)
frames    98 frames per sector
bytes     33 bytes per frame (24+1+8 = data + subchannel + error correction)
*/

enum GDROM_AREA {
    GD_AREA_LOW = 0,
    GD_AREA_HIGH = 1,
};

enum CDROM_TRACK_MODE {
    CDMODE_AUDIO,
    CDMODE_MODE1,
    CDMODE_MODE2,
};

struct CDROM_cue_track {
    int track_no{};
    i32 session{1}; // GD-ROM: low=1/high=2
    CDROM_TRACK_MODE mode{};
    GDROM_AREA area{};
    int file_index{};
    u32 sector_size{2352};

    u32 pregap_lba{};
    u32 file_lba{};

    u32 idx0_lba{};
    u32 idx1_lba{};
    u32 num_sectors{};
};

struct GDROM_TOC {
    u8 data[102 * 4]{}; // BIOS expects 99 + leadout
};

struct CDROM_DISC {
    GDROM_TOC gdrom_toc[2];
    simplebuf8 data{};
    disc_reader reader{};
    bool valid{};
    bool cdda_bigendian{};
    u32 end_of_last_track{};
    u32 num_tracks{};
    u32 disc_format{8}; // GD-ROM disc-format nibble reported to the BIOS: 8=GD-ROM, 2=CD-ROM/XA, 3=CD-Extra, 1=CD-ROM, 0=CD-DA

    // MIL-CD: a compacted CD-R rip stores the data track right after the audio track, but the
    // ISO inside addresses files by ABSOLUTE LBA, as if the track sat at its true high FAD.
    u32 mil_bias{}, mil_lo{}, mil_hi{};
    u32 phys_lba(u32 lba) const { return (mil_bias && lba >= mil_lo && lba < mil_hi) ? lba - mil_bias : lba; }
    void reconstruct_multisession();

    u32 num_sessions() const;
    void session_info(u32 session, i32 &first_track, u32 &start_fad) const;
    void compute_disc_meta();
    bool parse_cue(multi_file_set &mfs);
    bool parse_iso(multi_file_set &mfs);
    bool build_single_file_disc(multi_file_set &mfs);
    u8 *ptr_to_data(u32 lba);
    u8 *ptr_to_data_abs(u32 lba);
    u8 *ptr_to_data_logical(u32 lba);
    const u8 *try_sector(u32 fad, bool &pending);
    void prefetch(u32 fad, u32 count);
    void build_gdrom_toc(GDROM_TOC &toc, GDROM_AREA area, multi_file_set &mfs);
    bool parse_gdi(multi_file_set &mfs);
    bool parse_cdi(multi_file_set &mfs);
    u32 get_track_from_LBA(u32 LBA);
    void global_CD_time(u32 LBA, u32 &mm, u32 &ss, u32 &ff);
    void track_CD_time(u32 LBA, u32 &track_num, u32 &index, u32 &mm, u32 &ss, u32 &ff);
    std::vector<CDROM_cue_track> tracks{};

    struct {
        u32 track_num=0;
    } parse{};
};

namespace CD {
    static constexpr u32 LEAD_IN_LBA = 150;

    inline u32 logical_to_abs_lba(u32 lba) {
        return lba + LEAD_IN_LBA;
    }

    inline u32 abs_to_logical_lba(u32 lba) {
        return lba >= LEAD_IN_LBA ? lba - LEAD_IN_LBA : 0;
    }

    inline void lba_to_msf(u32 lba, u8 &m, u8 &s, u8 &f) {
        m = lba / (60 * 75);
        lba %= (60 * 75);
        s = lba / 75;
        f = lba % 75;
    }

    inline u32 msf_to_lba(u32 m, u32 s, u32 f) {
        return (m * 60 * 75) + (s * 75) + f;
    }
}
