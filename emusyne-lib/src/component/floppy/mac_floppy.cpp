//
// Created by . on 8/5/24.
//
#include <cassert>
#include <cctype>
#include <cstring>
#include <cstdio>

#include <cmath>

#include "helpers/multisize_memaccess.h"
#include "helpers/jsm_string.h"

#include <vector>
#include "mac_floppy.h"

namespace floppy::mac {
static bool ext_is(const char *fname, const char *ext)
{
    if (!fname || !ext) return false;
    size_t flen = strlen(fname);
    size_t elen = strlen(ext);
    if (elen > flen) return false;
    const char *tail = fname + flen - elen;
    for (size_t i = 0; i < elen; i++)
        if (tolower(static_cast<u8>(tail[i])) != tolower(static_cast<u8>(ext[i])))
            return false;
    return true;
}

// Sony GCR has 5 speed zones of 16 tracks each, 12..8 sectors per track. MFM (1.44MB) is not
// zoned at all: a flat 18 sectors on every cylinder.
static u32 sectors_in_track(u32 track_id, bool mfm)
{
    if (mfm) return 18;
    u32 zone = track_id / 16;
    if (zone > 4) zone = 4;
    return 12 - zone;
}

// MAME!
static constexpr u8 gcr6fw_tb[0x40] =
        {
                0x96, 0x97, 0x9a, 0x9b, 0x9d, 0x9e, 0x9f, 0xa6,
                0xa7, 0xab, 0xac, 0xad, 0xae, 0xaf, 0xb2, 0xb3,
                0xb4, 0xb5, 0xb6, 0xb7, 0xb9, 0xba, 0xbb, 0xbc,
                0xbd, 0xbe, 0xbf, 0xcb, 0xcd, 0xce, 0xcf, 0xd3,
                0xd6, 0xd7, 0xd9, 0xda, 0xdb, 0xdc, 0xdd, 0xde,
                0xdf, 0xe5, 0xe6, 0xe7, 0xe9, 0xea, 0xeb, 0xec,
                0xed, 0xee, 0xef, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6,
                0xf7, 0xf9, 0xfa, 0xfb, 0xfc, 0xfd, 0xfe, 0xff,
        };

// Each zone's track at 30318342/divisor cells per revolution with a fixed 1.979us cell period
static constexpr f64 track_RPM[5] = {
        394.0, 429.0, 472.0, 525.0, 590.0
};

void DISC::save()
{
}
bool DISC::load(const char *fname, BUF &b)
{
    // DiskCopy 4.2: 84-byte header ending in the 0x0100 magic at offset 82.
    auto *bp = static_cast<u8 *>(b.ptr);
    bool is_dc42 = b.size >= 84 && cR16_be(bp, 82) == 0x0100 && bp[0] <= 63;
    if (is_dc42 || ext_is(fname, ".image") || ext_is(fname, ".dc42"))
        return load_dc42(b);

    // Raw sector image: 400K single-sided = 0x02, 800K = 0x22, 1.44MB HD = MFM.
    mfm = (b.size == 1474560);
    u8 format_byte = (b.size > 409600) ? 0x22 : 0x02;
    return load_plain(b, format_byte);
}

void DISC::fill_tracks(u32 num_heads_in) {
    num_heads = num_heads_in;
    assert(num_heads == 1 || num_heads == 2);
    u64 track_radius = 395000 + 1875;
    for (u32 i = 0; i < 80; i++) {
        u32 num_sectors = sectors_in_track(i, mfm);
        u32 speed_group = i / 16;
        if (speed_group > 4) speed_group = 4;
        auto &track = disc.tracks[i];
        // Allocate for BOTH possible surfaces: an 800K image's dc42_load_gcr writes 2 heads'
        // sectors into this buffer (head_count=2), which overran a single-head allocation and
        // corrupted the heap. (Full 800K double-sided support -- keeping head 0's sectors and
        // giving the FDD a per-head bitstream -- is still TODO; this only stops the overflow.)
        track.unencoded_data.allocate(num_sectors * 512 * 2);
        track_radius -= 1875;
        track.id = i;
        track.head = 0;
        track.radius_mm = static_cast<f64>(track_radius) / 1000.0;
        track.length_mm = track.radius_mm * track.radius_mm * M_PI;
        // MFM media spins at a constant 300 RPM; only GCR is zoned CLV.
        track.rpm = mfm ? 300.0 : track_RPM[speed_group];

        auto *track_data = static_cast<u8 *>(track.unencoded_data.ptr);
        for (u32 h = 0; h < num_heads; h++) {
            for (u32 s = 0; s < num_sectors; s++) {
                const u32 idx = h * num_sectors + s;
                auto &sector = track.sectors[idx];
                sector.track = track.id;
                sector.head = static_cast<u8>(h);
                sector.sector = s;
                sector.info = 0x02;
                sector.tag = nullptr;
                sector.data = track_data + (idx * 512);
            }
        }
    }
}

u32 dc42_calc_checksum(const u8 *buf, u32 count, u32 chk)
{
    count >>= 1;
    while (count > 0) {
        u32 val = buf[0] & 0xFF;
        val = (val << 8) | (buf[1] & 0xFF);
        chk = (chk + val) & 0xFFFFFFFF;
        chk = ((chk >> 1) | (chk << 31)) & 0xFFFFFFFF;
        count -= 1;
        buf += 2;
    }

    return chk;
}

u8 *DISC::dc42_load_gcr(BUF &b, u32 head_count, u32 &check, u32 fmt)
{
    u8 *bptr = static_cast<u8 *>(b.ptr) + 84;

    check = 0;
    for (u32 tracki = 0; tracki < 80; tracki++) {
        auto &track = disc.tracks[tracki];
        u32 sector_count = sectors_in_track(tracki, mfm);
        u8 *sector_ptr = static_cast<u8 *>(track.unencoded_data.ptr);

        for (u32 headi = 0; headi < head_count; headi++) {
            for (u32 sectori = 0; sectori < sector_count; sectori++) {
                auto &sector = track.sectors[headi * sector_count + sectori];
                memcpy(sector_ptr, bptr, 512);
                sector.data = sector_ptr;
                sector.head = static_cast<u8>(headi);
                sector.info = static_cast<u8>(fmt);
                sector_ptr += 512;
                bptr += 512;

                check = dc42_calc_checksum(sector.data, 512, check);
            }
        }
    }
    return bptr;
}

i32 DISC::dc42_load_tags(u8 *bptr, u32 tags_size, u32 &check)
{
    check = 0;
    bool first = true; // DC42 excludes the very first sector's tag from the checksum
    // Tags follow the same track-outer, head-inner order as the data.
    for (u32 tracki = 0; tracki < disc.tracks.size(); tracki++) {
            auto &track = disc.tracks[tracki];
            u32 sector_count = sectors_in_track(tracki, mfm);
            track.tags_data.allocate(12 * sector_count * num_heads);
            u8 *td_buf = static_cast<u8 *>(track.tags_data.ptr);

          for (u32 headi = 0; headi < num_heads; headi++)
            for (u32 sectori = 0; sectori < sector_count; sectori++) {
                auto &sector = track.sectors[headi * sector_count + sectori];
                memcpy(td_buf, bptr, 12);
                sector.tag = td_buf;
                td_buf += 12;
                bptr += 12;

                if (!first) check = dc42_calc_checksum(sector.tag, 12, check);
                first = false;
            }
    }
    return true;
}

bool DISC::load_dc42(BUF &b)
{
    u32 check = 0;
    if (b.size < 84) return false;

    auto *bufptr = static_cast<u8 *>(b.ptr);
    u32 mn = cR16_be(bufptr, 82);
    printf("\nAttempting DC42 load. Filesize: %ld", b.size);
    if (mn != 0x0100) {
        printf("\nbad magic number! %04x", mn);
        return false;
    }
    if (bufptr[0] > 63) {
        printf("\nBad buf0 %d", bufptr[0]);
        return false;
    }

    u32 data_size = cR32_be(bufptr, 64);
    u32 tags_size = cR32_be(bufptr, 68);
    printf("\nDATA SIZE: %d", data_size);
    printf("\nTAGS SIZE: %d", tags_size);
    u32 data_check = cR32_be(bufptr, 72);
    u32 tags_check = cR32_be(bufptr, 76);

    u32 fmt = bufptr[81];

    u32 head_count = 0;
    switch (data_size) {
        case 400UL * 1024UL: head_count = 1; break;
        case 800UL * 1024UL: head_count = 2; break;
        default: assert(1 == 2); return false;
    }
    fill_tracks(head_count);
    u8 *bptr = dc42_load_gcr(b, head_count, check, fmt);

    if (!bptr) return false;

    if (data_check != check) {
        printf("\nData checksum error");
        return false;
    }

    if (tags_size > 0) {
        if (!dc42_load_tags(bptr, tags_size, check)) {
            printf("\nLoad tags fail!");
            return false;
        };
        if (tags_check != check) {
            // The tag checksum is notoriously unreliable in DiskCopy 4.2 images.
            printf("\ntag checksum mismatch (have %08x want %08x) -- ignoring, data is valid", check, tags_check);
        }
    }
    printf("\nLoad success!");
    printf("\nGenerating bits...");
    for (u32 tracki = 0; tracki < 80; tracki++) {
        auto &track = disc.tracks[tracki];
        encode_track(track);
    }

    return true;
}

bool DISC::load_plain(BUF &b, u8 format_byte)
{
    printf("\nDISC SIZE: %ldb %ldKb", b.size, b.size >> 10);
    auto *buf_ptr = static_cast<u8 *>(b.ptr);

    // Raw 800K (819200) is double-sided: each cylinder stores side 0's sectors then side 1's.
    const u32 heads = (b.size >= 819200) ? 2u : 1u;
    fill_tracks(heads);

    for (u32 i = 0; i < 80; i++) {
        auto &track = disc.tracks[i];
        u32 num_sectors = sectors_in_track(i, mfm);
        memcpy(track.unencoded_data.ptr, buf_ptr, 512 * num_sectors * heads);
        buf_ptr += 512 * num_sectors * heads;

        u8 *out_ptr = static_cast<u8 *>(track.unencoded_data.ptr);
        for (u32 h = 0; h < heads; h++) {
            for (u32 s = 0; s < num_sectors; s++) {
                auto &sector = track.sectors[h * num_sectors + s];
                sector.data = out_ptr;
                sector.info = format_byte;
                out_ptr += 512;
            }
        }

        encode_track(track);
    }
    return true;
}

// Thanks, MAME, again!
u32 gcr6_encode(const u8 va, const u8 vb, const u8 vc)
{
    u32 r = gcr6fw_tb[((va >> 2) & 0x30) | ((vb >> 4) & 0x0c) | ((vc >> 6) & 0x03)] << 24;
    r |= gcr6fw_tb[va & 0x3f] << 16;
    r |= gcr6fw_tb[vb & 0x3f] << 8;
    r |= gcr6fw_tb[vc & 0x3f];
    return r;
}

// CRC16-CCITT, poly 0x1021, init 0xFFFF, computed across the three A1 sync bytes and the mark
// as well as the field itself: the IBM System 34 rule that 1.44MB media is written with.
static u16 mfm_crc(u16 crc, u8 v)
{
    crc ^= static_cast<u16>(v) << 8;
    for (i32 i = 0; i < 8; i++)
        crc = (crc & 0x8000) ? static_cast<u16>((crc << 1) ^ 0x1021) : static_cast<u16>(crc << 1);
    return crc;
}

static void mfm_verify_track(const generic::TRACK<MAC_SECTORS_PER_TRACK, MAC_BITS_PER_SECTOR> &track,
                             u32 h, u32 &ok, u32 &bad)
{
    const auto &buf = (h == 0) ? track.encoded_data : track.encoded_data1;
    const u32 nb = buf.write.pos;
    std::vector<u8> by;
    u16 sh = 0; i32 cnt = -1;
    for (u32 i = 0; i < nb; i++) {
        sh = static_cast<u16>((sh << 1) | buf.data[i]);
        if (sh == 0x4489) { by.push_back(0xA1); cnt = 0; }
        else if (cnt >= 0 && ++cnt == 16) {
            u8 v = 0;
            for (i32 k = 0; k < 8; k++) v = static_cast<u8>((v << 1) | ((sh >> (14 - 2 * k)) & 1));
            by.push_back(v); cnt = 0;
        }
    }
    for (size_t i = 0; i + 3 < by.size(); i++) {
        if (!(by[i] == 0xA1 && by[i + 1] == 0xA1 && by[i + 2] == 0xA1)) continue;
        const u8 mark = by[i + 3];
        if (mark == 0xFE && i + 9 < by.size()) {
            u16 crc = 0xFFFF;
            for (i32 k = 0; k < 4; k++) crc = mfm_crc(crc, by[i + k]);
            for (i32 k = 4; k < 8; k++) crc = mfm_crc(crc, by[i + k]);
            const u16 want = static_cast<u16>((by[i + 8] << 8) | by[i + 9]);
            if (crc == want) ok++; else bad++;
        } else if (mark == 0xFB && i + 4 + 512 + 1 < by.size()) {
            u16 crc = 0xFFFF;
            for (i32 k = 0; k < 4; k++) crc = mfm_crc(crc, by[i + k]);
            for (i32 k = 0; k < 512; k++) crc = mfm_crc(crc, by[i + 4 + k]);
            const u16 want = static_cast<u16>((by[i + 4 + 512] << 8) | by[i + 4 + 513]);
            if (crc == want) ok++; else bad++;
        }
    }
}

// IBM System 34 MFM, as a SuperDrive writes 1.44MB media: 18 sectors x 512b on each of two
// surfaces, 80 cylinders, a constant 300 RPM at 500 kbit/s: 12500 raw bytes, 200000 cells, per
// revolution. No speed zoning and no sector interleave, both of which GCR needs.
void DISC::encode_track_mfm(generic::TRACK<MAC_SECTORS_PER_TRACK, MAC_BITS_PER_SECTOR> &track)
{
    constexpr u32 SECTORS = 18;
    constexpr u32 GAP4A = 80, SYNCLEN = 12, GAP1 = 50, GAP2 = 22, GAP3 = 84;
    constexpr u32 CELLS_PER_REV = 200000;

    track.encoded_data.write.pos = 0;
    track.encoded_data1.write.pos = 0;
    for (u32 h = 0; h < 2; h++) {
        auto &buf = (h == 0) ? track.encoded_data : track.encoded_data1;
        u8 last = 0; // previous DATA bit -- MFM's clock bit depends on it
        auto wr = [&](u8 v) {
            for (i32 i = 7; i >= 0; i--) {
                const u8 d = (v >> i) & 1;
                buf.write_bits(1, (!last && !d) ? 1 : 0); // clock only between two zero data bits
                buf.write_bits(1, d);
                last = d;
            }
        };
        auto wrn = [&](u8 v, u32 n) { for (u32 i = 0; i < n; i++) wr(v); };
        // A1/C2 sync marks omit one clock bit on purpose; that violation is exactly what makes
        // them findable in the cell stream.
        auto sync_a1 = [&]() { buf.write_bits(16, 0x4489); last = 1; };
        auto sync_c2 = [&]() { buf.write_bits(16, 0x5224); last = 0; };

        wrn(0x4E, GAP4A);
        wrn(0x00, SYNCLEN);
        sync_c2(); sync_c2(); sync_c2(); wr(0xFC); // index address mark
        wrn(0x4E, GAP1);

        for (u32 sn = 0; sn < SECTORS; sn++) {
            auto &sector = track.sectors[h * SECTORS + sn];
            wrn(0x00, SYNCLEN);
            sync_a1(); sync_a1(); sync_a1(); wr(0xFE); // ID address mark
            u16 crc = 0xFFFF;
            crc = mfm_crc(crc, 0xA1); crc = mfm_crc(crc, 0xA1);
            crc = mfm_crc(crc, 0xA1); crc = mfm_crc(crc, 0xFE);
            // Sector numbers in the ID field are 1-based; size code 2 = 512 bytes.
            const u8 idf[4] = {static_cast<u8>(track.id), static_cast<u8>(h),
                                static_cast<u8>(sn + 1), 2};
            for (u8 v : idf) { wr(v); crc = mfm_crc(crc, v); }
            wr(static_cast<u8>(crc >> 8)); wr(static_cast<u8>(crc & 0xFF));

            wrn(0x4E, GAP2);
            wrn(0x00, SYNCLEN);
            sync_a1(); sync_a1(); sync_a1(); wr(0xFB); // data address mark
            crc = 0xFFFF;
            crc = mfm_crc(crc, 0xA1); crc = mfm_crc(crc, 0xA1);
            crc = mfm_crc(crc, 0xA1); crc = mfm_crc(crc, 0xFB);
            const u8 *d = sector.data;
            for (u32 i = 0; i < 512; i++) {
                const u8 v = d ? d[i] : 0;
                wr(v); crc = mfm_crc(crc, v);
            }
            wr(static_cast<u8>(crc >> 8)); wr(static_cast<u8>(crc & 0xFF));
            wrn(0x4E, GAP3);
        }
        // Gap 4b pads out to the drive's fixed cell count so a revolution is the right length.
        while (buf.write.pos + 16 <= CELLS_PER_REV) wr(0x4E);
        while (buf.write.pos < CELLS_PER_REV) buf.write_bits(1, 0);
    }
    track.encoded_data.num_bits = track.encoded_data.write.pos;
    track.encoded_data1.num_bits = track.encoded_data1.write.pos;
}

void DISC::encode_track(generic::TRACK<MAC_SECTORS_PER_TRACK, MAC_BITS_PER_SECTOR> &track)
{
    if (mfm) { encode_track_mfm(track); return; }

    // Thank-you to MAME for this!
    // 30318342 = 60.0 / 1.979e-6
    static constexpr u32 cells_per_speed_zone[5] = {
            30318342 / 394,
            30318342 / 429,
            30318342 / 472,
            30318342 / 525,
            30318342 / 590
    };

    u8 notag[12] = {};

    u32 speed_zone = track.id / 16;
    if (speed_zone > 4)
        speed_zone = 4;

    u32 sectors = 12 - speed_zone;
    u32 pregap = cells_per_speed_zone[speed_zone] - 6208 * sectors;

    // 2:1 sector interleave: a real Mac GCR disk stores logical sectors physically 2 apart so
    // the CPU can process one sector before the next comes under the head. The .Sony driver
    // reading logical sectors in order then waits one slot-gap, not a whole revolution.
    u8 phys2log[12];
    { u32 si = 0; for (u32 i = 0; i < sectors; i++) { phys2log[si] = static_cast<u8>(i); si = (si + 2) % sectors; if (si == 0) si++; } }

    track.encoded_data.write.pos = 0;
    track.encoded_data1.write.pos = 0;
    const u32 heads = (num_heads >= 2) ? 2u : 1u;
    for (u32 h = 0; h < heads; h++) {
    auto &buf = (h == 0) ? track.encoded_data : track.encoded_data1;
    u32 prepregap = pregap % 48;
    if (prepregap >= 24) {
        buf.write_bits(prepregap - 24, 0xff3fcf);
        buf.write_bits(24, 0xf3fcff);
    } else
        buf.write_bits(prepregap, 0xf3fcff);

    for (u32 i = 0; i != pregap / 48; i++) {
        buf.write_bits(24, 0xff3fcf);
        buf.write_bits(24, 0xf3fcff);
    }

    for (u32 s = 0; s != sectors; s++) {
        auto &sector = track.sectors[h * sectors + phys2log[s]];
        for (u32 i = 0; i != 8; i++) {
            buf.write_bits(24, 0xff3fcf);
            buf.write_bits(24, 0xf3fcff);
        }

        buf.write_bits(24, 0xd5aa96);
        buf.write_bits(8, gcr6fw_tb[sector.track & 0x3f]);
        buf.write_bits(8, gcr6fw_tb[sector.sector & 0x3f]);
        buf.write_bits(8, gcr6fw_tb[(sector.track & 0x40 ? 1 : 0) | (sector.head ? 0x20 : 0)]);
        buf.write_bits(8, gcr6fw_tb[sector.info & 0x3f]);
        u8 check = sector.track ^ sector.sector ^ ((sector.track & 0x40 ? 1 : 0) | (sector.head ? 0x20 : 0)) ^ sector.info;
        buf.write_bits(8, gcr6fw_tb[check & 0x3f]);
        buf.write_bits(24, 0xdeaaff);

        buf.write_bits(24, 0xff3fcf);
        buf.write_bits(24, 0xf3fcff);

        buf.write_bits(24, 0xd5aaad);
        buf.write_bits(8, gcr6fw_tb[sector.sector & 0x3f]);

        const u8 *data = sector.tag;
        if (!data)
            data = notag;

        u8 ca = 0, cb = 0, cc = 0;
        for (i32 i = 0; i < 175; i++) {
            if (i == 4)
                data = sector.data - 3 * 4;

            u8 va = data[3 * i];
            u8 vb = data[3 * i + 1];
            u8 vc = i != 174 ? data[3 * i + 2] : 0;

            cc = (cc << 1) | (cc >> 7);
            const u16 suma = ca + va + (cc & 1);
            ca = suma;
            va = va ^ cc;
            const u16 sumb = cb + vb + (suma >> 8);
            cb = sumb;
            vb = vb ^ ca;
            // Only the checksum ACCUMULATION is skipped on the final group; the vc XOR still runs.
            if (i != 174)
                cc = cc + vc + (sumb >> 8);
            vc = vc ^ cb;

            const u32 nb = i != 174 ? 32 : 24;
            buf.write_bits(nb, gcr6_encode(va, vb, vc) >> (32 - nb));
        }

        buf.write_bits(32, gcr6_encode(ca, cb, cc));
        buf.write_bits(32, 0xdeaaffff);
    }
    } // per-head revolution
    track.encoded_data.num_bits = track.encoded_data.write.pos;
    track.encoded_data1.num_bits = track.encoded_data1.write.pos;
}
}