// Created by . on 8/5/24.
//

#pragma once
#include "generic_floppy.h"
namespace floppy::mac {

// 36 = both surfaces of the densest cylinder, MFM: 18 sectors x 2 heads. GCR needs only 24,
// 12 x 2; the .Sony driver finds each sector by its GCR address mark, which encodes the side.
static constexpr i32 MAC_SECTORS_PER_TRACK = 36;
// 1.44MB MFM runs 500 kbit/s at a constant 300 RPM = 12500 raw bytes = 200000 cells. GCR's
// fastest zone needs only 76950.
static constexpr i32 MAC_BITS_PER_SECTOR = 5600;

struct DISC {

    generic::DISC<80, MAC_SECTORS_PER_TRACK, MAC_BITS_PER_SECTOR> disc{};
    bool write_protect{true};
    // 1.44MB HD media: MFM cells, 18 sectors/track, constant 300 RPM, no GCR speed zoning.
    bool mfm{};
    u32 num_heads{};
    void set_pwm_dutycycle(i64 to);

    void save();
    bool load(const char *fname, BUF &b);
    void fill_tracks(u32 num_heads);

    u8 *dc42_load_gcr(BUF &b, u32 head_count, u32 &check, u32 fmt);
    i32 dc42_load_tags(u8 *bptr, u32 tags_size, u32 &check);
    bool load_dc42(BUF &b);
    bool load_plain(BUF &b, u8 format_byte);
    void encode_track(generic::TRACK<MAC_SECTORS_PER_TRACK, MAC_BITS_PER_SECTOR> &track);
    void encode_track_mfm(generic::TRACK<MAC_SECTORS_PER_TRACK, MAC_BITS_PER_SECTOR> &track);
};
}
