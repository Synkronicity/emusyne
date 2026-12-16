#include <algorithm>
#include <vector>

#include "scsi_device.h"

// An audio CD in the drive (MMC-3): its TOC, READ CD of its 2352-byte CD-DA sectors with their sub-channel, the
// position READ SUB-CHANNEL reports, and data reads refused, as the disc has no data track.
namespace SCSI {

namespace {

constexpr u8 status_good = 0x00, status_check = 0x02;
constexpr u8 sense_medium_error = 0x03, sense_illegal_request = 0x05;
constexpr u32 lead_in = 150; // MSF 00:02:00 is LBA 0
constexpr u8 audio_adr_control = 0x10; // ADR 1 (position), control 0: two-channel audio, no pre-emphasis

u8 bcd(u32 v) { return static_cast<u8>((v / 10) << 4 | (v % 10)); }

void push_msf(std::vector<u8> &out, u32 frames, bool as_bcd) {
    const u32 m = frames / (60 * 75), s = frames / 75 % 60, f = frames % 75;
    out.push_back(as_bcd ? bcd(m) : static_cast<u8>(m));
    out.push_back(as_bcd ? bcd(s) : static_cast<u8>(s));
    out.push_back(as_bcd ? bcd(f) : static_cast<u8>(f));
}

void push_address(std::vector<u8> &out, u32 lba, bool msf) {
    if (msf) {
        out.push_back(0);
        push_msf(out, lba + lead_in, false);
    } else {
        for (int shift = 24; shift >= 0; shift -= 8) out.push_back(static_cast<u8>(lba >> shift));
    }
}

void fit(std::vector<u8> &data_in, const u8 *cdb) {
    const u32 want = (static_cast<u32>(cdb[7]) << 8) | cdb[8];
    if (data_in.size() > want) data_in.resize(want);
}

void put_length(std::vector<u8> &data_in) {
    const u16 len = static_cast<u16>(data_in.size() - 2);
    data_in[0] = static_cast<u8>(len >> 8);
    data_in[1] = static_cast<u8>(len);
}

// CRC-16 (x^16 + x^12 + x^5 + 1) of a Q sub-channel's 10 bytes, inverted, as the disc carries it.
u16 q_crc(const u8 *q) {
    u16 crc = 0;
    for (int n = 0; n < 10; ++n) {
        crc ^= static_cast<u16>(q[n] << 8);
        for (int bit = 0; bit < 8; ++bit) crc = static_cast<u16>(crc & 0x8000 ? (crc << 1) ^ 0x1021 : crc << 1);
    }
    return static_cast<u16>(~crc);
}

} // namespace

void device::attach_audio(std::vector<audio_track> tracks, bool (*read)(void *, u64, u8 *, u64), void *context) {
    close();
    audio_tracks = std::move(tracks);
    read_at = read;
    read_context = context;
    block_size = 2048;
    size_bytes = static_cast<u64>(audio_leadout()) * block_size;
    audio_head = 0;
    is_cdrom = read_only = true;
    media_changed = true;
}

u32 device::audio_leadout() const { return audio_tracks.empty() ? 0 : audio_tracks.back().start + audio_tracks.back().sectors; }

u32 device::audio_track_of(u32 lba) const {
    u32 n = 0;
    while (n + 1 < audio_tracks.size() && lba >= audio_tracks[n + 1].start) ++n;
    return n;
}

// The 12 bytes of a sector's Q sub-channel (mode 1: its track, index and times). Index 1 and a time counting up from
// the track's start: attach_audio's tracks have no pregaps.
void device::audio_q(u32 lba, u8 *q) const {
    const u32 track = audio_track_of(lba);
    const u32 relative = lba - std::min(lba, audio_tracks[track].start);
    std::vector<u8> msf;
    push_msf(msf, relative, true);
    push_msf(msf, lba + lead_in, true);
    q[0] = 0x01; // control 0 (audio) high, ADR 1 low
    q[1] = bcd(track + 1);
    q[2] = 0x01; // index 1
    q[3] = msf[0], q[4] = msf[1], q[5] = msf[2];
    q[6] = 0;
    q[7] = msf[3], q[8] = msf[4], q[9] = msf[5];
    const u16 crc = q_crc(q);
    q[10] = static_cast<u8>(crc >> 8);
    q[11] = static_cast<u8>(crc);
}

bool device::audio_command(const u8 *cdb, u32 cdb_len, std::vector<u8> &data_in, u8 &status) {
    const u32 tracks = static_cast<u32>(audio_tracks.size()), leadout = audio_leadout();
    const auto refuse = [&](u8 key, u8 asc) {
        set_sense(key, asc, 0x00);
        status = status_check;
        return true;
    };
    switch (cdb[0]) {
    case 0x08: case 0x28: case 0xA8: // READ(6/10/12)
    case 0x44: // READ HEADER
        return refuse(sense_illegal_request, 0x64); // ILLEGAL MODE FOR THIS TRACK: no data track

    case 0x43: { // READ TOC
        if (cdb_len < 10) return refuse(sense_illegal_request, 0x24);
        const bool msf = (cdb[1] & 0x02) != 0;
        u8 format = cdb[2] & 0x0F;
        if (format == 0) format = (cdb[9] >> 6) & 0x03; // the SFF-8020 field
        const u8 start = cdb[6];
        data_in.assign(4, 0);
        if (format == 0) {
            if (start > tracks && start != 0xAA) return refuse(sense_illegal_request, 0x24);
            data_in[2] = 1;
            data_in[3] = static_cast<u8>(tracks);
            for (u32 n = start ? start - 1 : 0; start != 0xAA && n < tracks; ++n) {
                data_in.insert(data_in.end(), {0, audio_adr_control, static_cast<u8>(n + 1), 0});
                push_address(data_in, audio_tracks[n].start, msf);
            }
            data_in.insert(data_in.end(), {0, audio_adr_control, 0xAA, 0});
            push_address(data_in, leadout, msf);
        } else if (format == 1) { // the sessions: one, its first track at 0
            data_in[2] = data_in[3] = 1;
            data_in.insert(data_in.end(), {0, audio_adr_control, 1, 0});
            push_address(data_in, 0, msf);
        } else if (format == 2) { // the full TOC: points A0 to A2, then the tracks, in MSF
            data_in[2] = data_in[3] = 1;
            const auto point = [&](u8 p, u32 pmin, u32 psec, u32 pframe) {
                data_in.insert(data_in.end(), {1, audio_adr_control, 0, p, 0, 0, 0, 0, static_cast<u8>(pmin),
                                               static_cast<u8>(psec), static_cast<u8>(pframe)});
            };
            point(0xA0, 1, 0x00, 0); // the first track; disc type 00h: CD-DA or CD-ROM
            point(0xA1, tracks, 0, 0);
            const u32 out = leadout + lead_in;
            point(0xA2, out / (60 * 75), out / 75 % 60, out % 75);
            for (u32 n = 0; n < tracks; ++n) {
                const u32 at = audio_tracks[n].start + lead_in;
                point(static_cast<u8>(n + 1), at / (60 * 75), at / 75 % 60, at % 75);
            }
        } else {
            return refuse(sense_illegal_request, 0x24);
        }
        put_length(data_in);
        fit(data_in, cdb);
        status = status_good;
        return true;
    }

    case 0xBE: case 0xB9: { // READ CD, READ CD MSF
        if (cdb_len < 12) return refuse(sense_illegal_request, 0x24);
        const u8 type = (cdb[1] >> 2) & 7;
        if (type > 1) return refuse(sense_illegal_request, 0x64); // a data sector type: this disc has none
        u32 lba, count;
        if (cdb[0] == 0xBE) {
            lba = (static_cast<u32>(cdb[2]) << 24) | (static_cast<u32>(cdb[3]) << 16) | (static_cast<u32>(cdb[4]) << 8) | cdb[5];
            count = (static_cast<u32>(cdb[6]) << 16) | (static_cast<u32>(cdb[7]) << 8) | cdb[8];
        } else {
            const u32 from = (cdb[3] * 60u + cdb[4]) * 75u + cdb[5], to = (cdb[6] * 60u + cdb[7]) * 75u + cdb[8];
            if (from < lead_in || to < from) return refuse(sense_illegal_request, 0x24);
            lba = from - lead_in;
            count = to - from;
        }
        if (lba >= leadout || count > leadout - lba) return refuse(sense_illegal_request, 0x21); // LBA out of range
        const u8 flags = cdb[9], sub = cdb[10] & 7;
        // An audio sector is all user data: any of sync, header, user data or EDC asks for its 2352 bytes.
        const u32 main = (flags & 0xF8) ? 2352 : 0;
        const u32 c2 = ((flags >> 1) & 3) == 1 ? 294 : ((flags >> 1) & 3) == 2 ? 296 : 0;
        if (sub != 0 && sub != 1 && sub != 2 && sub != 4) return refuse(sense_illegal_request, 0x24);
        const u32 sub_bytes = sub == 2 ? 16 : sub ? 96 : 0;
        const u32 per = main + c2 + sub_bytes;
        // A drive streams a READ CD of any length as the host takes it; this one holds a command's whole transfer, so
        // one of more than 16 MB (about 95 seconds of audio, far past what a player asks for at once) is refused
        // rather than held: a single READ CD can name the whole disc, about 1 GB.
        if (static_cast<u64>(count) * per > (u64{16} << 20)) return refuse(sense_illegal_request, 0x24);
        status = status_good;
        if (!count) return true;
        std::vector<u8> audio;
        if (main) {
            audio.resize(static_cast<size_t>(count) * 2352);
            if (!read_at(read_context, static_cast<u64>(lba) * 2352, audio.data(), audio.size()))
                return refuse(sense_medium_error, 0x11); // UNRECOVERED READ ERROR
        }
        data_in.assign(static_cast<size_t>(count) * per, 0);
        for (u32 n = 0; n < count; ++n) {
            u8 *out = data_in.data() + static_cast<size_t>(n) * per;
            if (main) std::copy_n(audio.data() + static_cast<size_t>(n) * 2352, 2352, out);
            u8 *subchannel = out + main + c2;
            if (sub == 1 || sub == 2) {
                u8 q[12];
                audio_q(lba + n, q);
                if (sub == 2) std::copy_n(q, 12, subchannel);
                else
                    for (int bit = 0; bit < 96; ++bit) // raw P-W: a bit of each channel a byte, Q in bit 6
                        if (q[bit / 8] & (0x80 >> (bit % 8))) subchannel[bit] |= 0x40;
            }
        }
        audio_head = lba + count - 1;
        return true;
    }

    case 0x42: { // READ SUB-CHANNEL
        if (cdb_len < 10) return refuse(sense_illegal_request, 0x24);
        const bool msf = (cdb[1] & 0x02) != 0, subq = (cdb[2] & 0x40) != 0;
        const u8 format = cdb[3];
        data_in.assign(4, 0);
        data_in[1] = 0x15; // no current audio status: the drive plays nothing itself
        if (subq) {
            if (format == 1) { // the current position: the last sector read
                const u32 track = audio_track_of(audio_head);
                data_in.insert(data_in.end(), {0x01, audio_adr_control, static_cast<u8>(track + 1), 1});
                push_address(data_in, audio_head, msf);
                const u32 relative = audio_head - std::min(audio_head, audio_tracks[track].start);
                if (msf) {
                    data_in.push_back(0);
                    push_msf(data_in, relative, false);
                } else {
                    for (int shift = 24; shift >= 0; shift -= 8) data_in.push_back(static_cast<u8>(relative >> shift));
                }
            } else if (format == 2 || format == 3) { // media catalogue number, ISRC: none on this disc
                data_in.insert(data_in.end(), 20, 0);
                data_in[4] = format;
                if (format == 3) data_in[6] = cdb[6];
            } else {
                return refuse(sense_illegal_request, 0x24);
            }
            const u16 len = static_cast<u16>(data_in.size() - 4);
            data_in[2] = static_cast<u8>(len >> 8);
            data_in[3] = static_cast<u8>(len);
        }
        fit(data_in, cdb);
        status = status_good;
        return true;
    }

    default: return false;
    }
}

} // namespace SCSI
