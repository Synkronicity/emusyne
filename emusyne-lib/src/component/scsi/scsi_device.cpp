#include <cstdio>
#include <vector>
#include <algorithm>
#include <cstring>
#include <string>

#include "helpers/report_unmodelled.h"
#include "scsi_device.h"
#include "helpers/stall_watch.h"

namespace SCSI {

static constexpr u8 STATUS_GOOD = 0x00;
static constexpr u8 STATUS_CHECK_CONDITION = 0x02;

static constexpr u8 SENSE_NOT_READY = 0x02;
static constexpr u8 SENSE_ILLEGAL_REQUEST = 0x05;
static constexpr u8 SENSE_DATA_PROTECT = 0x07;
static constexpr u8 SENSE_UNIT_ATTENTION = 0x06;

static void append_cd_capabilities(std::vector<u8> &data)
{
    // MMC CD capabilities and mechanical status page. Speeds are reported in kilobytes per second.
    const size_t at = data.size();
    data.resize(at + 22, 0);
    data[at] = 0x2A;
    data[at + 1] = 0x14;
    data[at + 4] = 0x12; // MODE2 Form 1 and XA commands
    data[at + 8] = 0x02;
    data[at + 9] = 0xC0; // 4x maximum read speed
    data[at + 10] = 0x01;
    data[at + 11] = 0x00; // 256 volume levels
    data[at + 14] = 0x02;
    data[at + 15] = 0xC0; // 4x current read speed
}

device::~device()
{
    if (fp) fclose(fp);
}

static bool seek_file(FILE *file, u64 offset)
{
#if defined(_WIN32)
    return _fseeki64(file, static_cast<__int64>(offset), SEEK_SET) == 0;
#else
    return fseeko(file, static_cast<off_t>(offset), SEEK_SET) == 0;
#endif
}

static u64 file_position(FILE *file)
{
#if defined(_WIN32)
    return static_cast<u64>(_ftelli64(file));
#else
    return static_cast<u64>(ftello(file));
#endif
}

bool device::open(const char *path, bool cdrom, u64 offset, u64 length)
{
    resident = nullptr; mapped = nullptr;
    if (fp) { fclose(fp); fp = nullptr; }
    fp = fopen(path, cdrom ? "rb" : "r+b");
    if (!fp) return false;
    if (!seek_file(fp, 0) || fseek(fp, 0, SEEK_END) != 0) {
        close();
        return false;
    }
    const u64 physical_size = file_position(fp);
    if (offset > physical_size || length > physical_size - offset) {
        close();
        return false;
    }
    file_offset = offset;
    size_bytes = length ? length : physical_size - offset;
    if (!seek_file(fp, file_offset)) {
        close();
        return false;
    }
    is_cdrom = cdrom;
    read_only = cdrom;
    block_size = cdrom ? 2048 : 512;
    media_changed = true;
    return true;
}

bool device::open_disc(multi_file_set &mfs)
{
    resident = nullptr; mapped = nullptr;
    if (fp) { fclose(fp); fp = nullptr; }
    disc.data.prefer_file_backed = mfs.prefer_mmap;
    if (!disc.parse_cue(mfs) && !disc.parse_iso(mfs)) return false;
    is_cdrom = true;
    read_only = true;
    block_size = 2048;
    size_bytes = static_cast<u64>(disc.end_of_last_track >= 150 ? disc.end_of_last_track - 149 : 0) * 2048;
    media_changed = true;
    return true;
}

void device::attach_resident(storage::resident_disk &image, bool cdrom) {
    close(); resident = &image; size_bytes = image.size(); block_size = cdrom ? 2048 : 512;
    is_cdrom = read_only = cdrom; media_changed = true;
    classify_xbox_disc();
}

void device::attach_reader(bool (*read)(void *, u64, u8 *, u64), void *context, u64 size, bool cdrom) {
    close(); read_at = read; read_context = context; size_bytes = size; block_size = cdrom ? 2048 : 512;
    is_cdrom = read_only = cdrom; media_changed = true;
    classify_xbox_disc();
}

// An Xbox game disc's partition has the XDVDFS volume descriptor at its sector 32.
void device::classify_xbox_disc() {
    dvd_video = false;
    if (ident != personality::xbox || !is_cdrom || block_size != 2048) return;
    std::vector<u8> sector;
    static constexpr char xdvdfs[] = "MICROSOFT*XBOX*MEDIA";
    dvd_video = read_blocks(32, 1, sector) && std::memcmp(sector.data(), xdvdfs, sizeof xdvdfs - 1) != 0;
    if (dvd_video) classify_dvd_video();
}

namespace {

u32 le32(const u8 *p) { return p[0] | p[1] << 8 | p[2] << 16 | static_cast<u32>(p[3]) << 24; }

struct iso_entry {
    std::string name;
    u32 lba{}, size{};
    bool directory{};
};

// An ISO 9660 directory's records (ECMA-119 9.1): a record's length, its extent at 2 and data length at 10 (both
// little-endian halves of both-byte-order fields), its flags at 25 (bit 1: a directory), its name's length at 32 and
// the name at 33. A record never crosses a sector: a zero length ends the sector's records.
std::vector<iso_entry> iso_directory(const std::vector<u8> &data) {
    std::vector<iso_entry> entries;
    for (size_t sector = 0; sector + 2048 <= data.size(); sector += 2048) {
        for (size_t at = sector; at < sector + 2048;) {
            const u8 length = data[at];
            if (length < 34 || at + length > sector + 2048) break;
            const u8 name_length = data[at + 32];
            if (33u + name_length <= length) {
                iso_entry e;
                e.lba = le32(&data[at + 2]);
                e.size = le32(&data[at + 10]);
                e.directory = (data[at + 25] & 2) != 0;
                e.name.assign(reinterpret_cast<const char *>(&data[at + 33]), name_length);
                if (const size_t version = e.name.find(';'); version != std::string::npos) e.name.resize(version);
                entries.push_back(std::move(e));
            }
            at += length;
        }
    }
    return entries;
}

bool ends_with(const std::string &text, const char *suffix) {
    const size_t n = std::strlen(suffix);
    return text.size() >= n && text.compare(text.size() - n, n, suffix) == 0;
}

// A DVD-Video sector is an MPEG-2 program stream pack: 00 00 01 BA, the MPEG-2 marker '01' in its byte 4's top bits,
// and pack stuffing by byte 13's low 3 bits. The PES packet after it carries the CSS scrambling control in its byte 6
// (bits 5-4, nonzero when scrambled) for video (E0-EF), audio (C0-DF) and private stream 1 (BD); navigation packs
// (private stream 2, BF) are never scrambled. 1: a scrambled pack, 0: an unscrambled one, -1: no such pack.
int pack_scrambled(const u8 *s) {
    if (s[0] || s[1] || s[2] != 1 || s[3] != 0xBA || (s[4] & 0xC0) != 0x40) return -1;
    const size_t pes = 14 + (s[13] & 7);
    if (pes + 7 > 2048 || s[pes] || s[pes + 1] || s[pes + 2] != 1) return -1;
    const u8 stream = s[pes + 3];
    if (stream != 0xBD && (stream < 0xC0 || stream > 0xEF)) return -1;
    return (s[pes + 6] & 0x30) != 0 ? 1 : 0;
}

} // namespace

void device::classify_dvd_video() {
    dvd_video_scrambled = false;
    dvd_video_regions = 0;
    const u64 sectors = size_bytes / 2048;
    std::vector<u8> data;
    // The VOB files of the ISO 9660 side's VIDEO_TS directory (a DVD-Video disc is a UDF bridge disc), or, without
    // one, sectors across the whole disc: only VOB sectors are packs.
    std::vector<std::pair<u64, u64>> ranges; // first sector, sectors
    const char *where = "the whole disc";
    if (read_blocks(16, 1, data) && data[0] == 1 && !std::memcmp(&data[1], "CD001", 5)) {
        const u32 root_lba = le32(&data[156 + 2]), root_size = le32(&data[156 + 10]);
        std::vector<u8> root;
        if (root_size && root_size <= 64 * 2048 && read_blocks(root_lba, (root_size + 2047) / 2048, root)) {
            for (const iso_entry &dir : iso_directory(root)) {
                if (!dir.directory || dir.name != "VIDEO_TS" || !dir.size || dir.size > 64 * 2048) continue;
                std::vector<u8> listing;
                if (!read_blocks(dir.lba, (dir.size + 2047) / 2048, listing)) break;
                for (const iso_entry &file : iso_directory(listing)) {
                    if (file.directory || !file.size) continue;
                    if (ends_with(file.name, ".VOB")) ranges.push_back({file.lba, (file.size + 2047) / 2048});
                    // VMGI_MAT (DVD-Video, VIDEO_TS.IFO): the region mask at byte 23h, a bit set per excluded region.
                    if (file.name == "VIDEO_TS.IFO" && read_blocks(file.lba, 1, data)) dvd_video_regions = data[0x23];
                }
                where = "VIDEO_TS's VOB files";
                break;
            }
        }
    }
    if (ranges.empty() && sectors > 1024) ranges.push_back({1024, sectors - 1024});
    u32 packs = 0, scrambled = 0;
    for (const auto &[first, count] : ranges) {
        const u64 samples = std::min<u64>(count, 32);
        for (u64 i = 0; i < samples; ++i) {
            const u64 lba = first + count * i / samples;
            if (lba >= sectors || !read_blocks(lba, 1, data)) continue;
            const int kind = pack_scrambled(data.data());
            if (kind < 0) continue;
            ++packs;
            scrambled += kind;
        }
    }
    dvd_video_scrambled = scrambled != 0;
    std::fprintf(stderr, "[dvd] DVD-Video disc: %s (%u of %u packs sampled from %s scrambled), region mask %02x\n",
                 dvd_video_scrambled ? "CSS-scrambled" : "not scrambled", scrambled, packs, where, dvd_video_regions);
}

void device::attach_mapped(const u8 *bytes, u64 size, bool cdrom) {
    close(); mapped = bytes; size_bytes = size; block_size = cdrom ? 2048 : 512;
    is_cdrom = cdrom; read_only = true; media_changed = true;
}

u8 device::read_command(u64 lba, u32 count, std::vector<u8> &out)
{
    const u64 len = static_cast<u64>(count) * block_size;
    if (start_at && read_at && block_size && lba <= size_bytes / block_size && len <= size_bytes - lba * block_size) {
        out.resize(static_cast<size_t>(len));
        const disc_answers answer = start_at(read_context, lba * block_size, out.data(), len);
        if (answer == DA_done) return STATUS_GOOD;
        if (answer == DA_started) return status_late;
    } else if (read_blocks(lba, count, out)) return STATUS_GOOD;
    // A read the medium cannot answer: LOGICAL BLOCK ADDRESS OUT OF RANGE, and said so (each of the first 64).
    static int told = 0;
    if (told < 64) {
        ++told;
        std::fprintf(stderr, "[scsi] a read past the medium: LBA %llu, %u blocks of %u bytes, the medium %llu bytes (%llu blocks): "
                             "LOGICAL BLOCK ADDRESS OUT OF RANGE\n",
                     static_cast<unsigned long long>(lba), count, block_size, static_cast<unsigned long long>(size_bytes),
                     static_cast<unsigned long long>(block_size ? size_bytes / block_size : 0));
    }
    report_unmodelled("SCSI device", "a read past the medium's end: LOGICAL BLOCK ADDRESS OUT OF RANGE (each logged as [scsi])");
    set_sense(SENSE_ILLEGAL_REQUEST, 0x21, 0x00); // LBA out of range
    return STATUS_CHECK_CONDITION;
}

u8 device::take_read(std::vector<u8> &data_in)
{
    const disc_answers answer = take_at(read_context, data_in.data(), data_in.size());
    if (answer == DA_started) return status_late;
    if (answer == DA_done) return STATUS_GOOD;
    report_unmodelled("SCSI device", "a started read the disc could not finish: LOGICAL BLOCK ADDRESS OUT OF RANGE");
    set_sense(SENSE_ILLEGAL_REQUEST, 0x21, 0x00);
    return STATUS_CHECK_CONDITION;
}

bool device::read_blocks(u64 lba, u32 count, std::vector<u8> &out)
{
    const jsm::stall::scope timed("disc/disk read (lba, blocks)", lba << 20 | (count & 0xfffff));
    if (!present()) return false;
    const u64 len = static_cast<u64>(count) * block_size;
    if (!block_size || lba > size_bytes / block_size || len > size_bytes - lba * block_size) return false;
    if (read_at) { out.resize(static_cast<size_t>(len)); return read_at(read_context, lba * block_size, out.data(), len); }
    if (resident) { out.resize(static_cast<size_t>(len)); return resident->read(lba * block_size, out); }
    if (mapped) { out.assign(mapped + lba * block_size, mapped + lba * block_size + len); return true; }
    if (disc.valid) {
        // A physical sector always carries 2048 user bytes: raw MODE1 skips sync+header (+16),
        // raw MODE2/XA Form 1 the subheader too (+24), but the LOGICAL block size is whatever
        // MODE SELECT last set, and on Mac CDs that is often 512.
        out.resize(static_cast<size_t>(len));
        u64 done = 0;
        while (done < len) {
            const u64 byte_off = lba * block_size + done;
            const u32 sector = static_cast<u32>(byte_off / 2048);
            const u32 in_sec = static_cast<u32>(byte_off % 2048);
            const u8 *slot = disc.ptr_to_data_abs(sector + 150);
            if (!slot) return false;
            const u32 tn = disc.get_track_from_LBA(sector + 150);
            const CDROM_cue_track &t = disc.tracks[tn < disc.num_tracks ? tn : 0];
            const u32 skip = (t.sector_size == 2048) ? 0 : (t.mode == CDMODE_MODE2 ? 24 : 16);
            const u64 chunk = std::min<u64>(2048 - in_sec, len - done);
            memcpy(out.data() + done, slot + skip + in_sec, static_cast<size_t>(chunk));
            done += chunk;
        }
        return true;
    }
    const u64 off = lba * block_size;
    out.resize(static_cast<size_t>(len));
    if (!seek_file(fp, file_offset + off)) return false;
    return fread(out.data(), 1, out.size(), fp) == out.size();
}

bool device::write_blocks(u64 lba, u32 count, const std::vector<u8> &in)
{
    if (!present()) return false;
    const u64 off = lba * block_size;
    const u64 len = static_cast<u64>(count) * block_size;
    if (read_only || mapped || !block_size || lba > size_bytes / block_size || len > size_bytes - off || in.size() < len) return false;
    if (resident) return resident->write(off, std::span(in).first(static_cast<size_t>(len)));
    if (!seek_file(fp, file_offset + off)) return false;
    const bool ok = fwrite(in.data(), 1, static_cast<size_t>(len), fp) == len;
    fflush(fp);
    return ok;
}

u32 device::expected_out_bytes(const u8 *cdb, u32 cdb_len) const
{
    if (cdb_len < 6) return 0;
    switch (cdb[0]) {
        case 0x0A: // WRITE(6)
            return (cdb[4] ? cdb[4] : 256u) * block_size;
        case 0x2A: // WRITE(10)
            if (cdb_len < 10) return 0;
            return ((static_cast<u32>(cdb[7]) << 8) | cdb[8]) * block_size;
        case 0x15: // MODE SELECT(6)
            return cdb[4];
        case 0xCE: // Apple AUDIO CONTROL
            return cdb_len >= 10 ? cdb[8] : 0;
        default: return 0;
    }
}

u8 device::command(const u8 *cdb, u32 cdb_len, std::vector<u8> &data_in, const std::vector<u8> &data_out)
{
    data_in.clear();
    if (cdb_len < 6) return STATUS_CHECK_CONDITION;

    // INQUIRY and REQUEST SENSE are exempt: the first describes the drive rather than the disc,
    // and the second is how the initiator collects the very sense data this sets.
    if (tray_open && cdb[0] != 0x12 && cdb[0] != 0x03) {
        set_sense(SENSE_NOT_READY, 0x3A, 0x02); // MEDIUM NOT PRESENT - TRAY OPEN
        return STATUS_CHECK_CONDITION;
    }
    // A medium change is reported once, to the first command that asks for anything real.
    if (media_changed && cdb[0] != 0x12 && cdb[0] != 0x03) {
        media_changed = false;
        set_sense(SENSE_UNIT_ATTENTION, 0x28, 0x00); // NOT READY TO READY, MEDIUM MAY HAVE CHANGED
        return STATUS_CHECK_CONDITION;
    }
    // An empty drive has no TOC or capacity to give; a made-up empty TOC reads to the Xbox
    // dashboard as an audio CD.
    if (present() && becoming_ready) switch (cdb[0]) {
        case 0x00: // TEST UNIT READY
        case 0x08: case 0x28: case 0xA8: // READ(6/10/12)
        case 0x25: case 0x2B: // READ CAPACITY, SEEK
        case 0x42: case 0x43: case 0x44: // READ SUB-CHANNEL, READ TOC, READ HEADER
        case 0x51: case 0x52: case 0xAD: // READ DISC/TRACK INFORMATION, READ DVD STRUCTURE
        case 0xB9: case 0xBE: // READ CD MSF, READ CD
            set_sense(SENSE_NOT_READY, 0x04, 0x01); // LOGICAL UNIT IS IN PROCESS OF BECOMING READY
            return STATUS_CHECK_CONDITION;
        default: break;
    }
    if (!audio_tracks.empty()) {
        u8 status = STATUS_GOOD;
        if (audio_command(cdb, cdb_len, data_in, status)) return status;
    }
    if (!present()) switch (cdb[0]) {
        case 0x08: case 0x28: case 0xA8: // READ(6/10/12)
        case 0x25: case 0x2B: // READ CAPACITY, SEEK
        case 0x42: case 0x43: case 0x44: // READ SUB-CHANNEL, READ TOC, READ HEADER
        case 0x51: case 0x52: case 0xAD: // READ DISC/TRACK INFORMATION, READ DVD STRUCTURE
        case 0xB9: case 0xBE: // READ CD MSF, READ CD
            set_sense(SENSE_NOT_READY, 0x3A, 0x01); // MEDIUM NOT PRESENT - TRAY CLOSED
            return STATUS_CHECK_CONDITION;
        default: break;
    }

    switch (cdb[0]) {
        case 0x00: // TEST UNIT READY
            if (present()) return STATUS_GOOD;
            set_sense(SENSE_NOT_READY, 0x3A, 0x01); // MEDIUM NOT PRESENT - TRAY CLOSED
            return STATUS_CHECK_CONDITION;

        case 0x03: { // REQUEST SENSE
            data_in.assign(18, 0);
            data_in[0] = 0x70; // current error, fixed format
            data_in[2] = sense_key;
            data_in[7] = 10; // additional length
            data_in[12] = sense_asc;
            data_in[13] = sense_ascq;
            const u32 want = cdb[4];
            if (want && data_in.size() > want) data_in.resize(want);
            set_sense(0, 0, 0);
            return STATUS_GOOD;
        }

        case 0x12: { // INQUIRY
            if (ident == personality::generic || ident == personality::xbox360) {
                data_in.assign(36, 0);
                data_in[0] = is_cdrom ? 0x05 : 0x00;
                data_in[1] = is_cdrom ? 0x80 : 0x00; // removable
                data_in[2] = 0x02; // ANSI SCSI-2
                data_in[3] = 0x02; // response format
                data_in[4] = 31; // additional length
                memset(&data_in[8], ' ', 28);
                memcpy(&data_in[8], "EMUSYNE ", 8);
                memcpy(&data_in[16], is_cdrom ? "CD-ROM          " : "HARD DISK       ", 16);
                memcpy(&data_in[32], "1.0 ", 4);
            } else if (is_cdrom) {
                // Apple's CD-ROM extension only adopts drives it recognizes, and it looks past the
                // strings: the ANSI/format bytes and the vendor-specific tail too. This is the
                // byte-exact 54-byte response of a real AppleCD 150.
                data_in.assign(54, 0);
                data_in[0] = 0x05; // CD-ROM
                data_in[1] = 0x80; // removable
                data_in[2] = 0x01;
                data_in[3] = 0x01;
                data_in[4] = 0x31; // additional length
                memcpy(&data_in[8], "SONY    ", 8);
                memcpy(&data_in[16], "CD-ROM CDU-8002 ", 16);
                memcpy(&data_in[32], "1.8g", 4);
                static constexpr u8 tail[] = {0xd0, 0x90, 0x27, 0x3e, 0x01, 0x04, 0x91, 0x00,
                                               0x18, 0x06, 0xf0, 0xfe};
                memcpy(&data_in[39], tail, sizeof(tail));
            } else {
                // Seagate ST225N: the Apple CD-ROM driver's bus scan INQUIRYs every ID and ABORTS
                // enumeration wholesale on a response it dislikes. Apple HD SC Setup also parses
                // the command-support extent list at bytes 36+.
                data_in.assign(54, 0);
                data_in[2] = 0x05;
                data_in[3] = 0x01; // CCS response format
                data_in[4] = 52; // additional length
                memset(&data_in[8], ' ', 28);
                memcpy(&data_in[8], " SEAGATE          ST225N1.00", 28);
                static constexpr u8 hdtail[] = {0x00, 0x08, 0x00, 0x99, 0xa0, 0x27, 0x34, 0x01,
                                                 0x04, 0xa0, 0x01, 0x18, 0x07, 0x00, 0xa0, 0x00,
                                                 0x00, 0xff};
                memcpy(&data_in[36], hdtail, sizeof(hdtail));
            }
            const u32 want = cdb[4];
            if (want && data_in.size() > want) data_in.resize(want);
            return STATUS_GOOD;
        }

        case 0x08: { // READ(6)
            const u64 lba = ((static_cast<u64>(cdb[1]) & 0x1F) << 16) | (static_cast<u64>(cdb[2]) << 8) | cdb[3];
            const u32 count = cdb[4] ? cdb[4] : 256u; // a zero count means 256 blocks
            return read_command(lba, count, data_in);
        }

        case 0x28: { // READ(10)
            if (cdb_len < 10) return STATUS_CHECK_CONDITION;
            const u64 lba = (static_cast<u64>(cdb[2]) << 24) | (static_cast<u64>(cdb[3]) << 16) |
                            (static_cast<u64>(cdb[4]) << 8) | cdb[5];
            const u32 count = (static_cast<u32>(cdb[7]) << 8) | cdb[8];
            if (!count) return STATUS_GOOD;
            return read_command(lba, count, data_in);
        }

        case 0x0A: { // WRITE(6)
            if (read_only) { set_sense(SENSE_DATA_PROTECT, 0x27, 0x00); return STATUS_CHECK_CONDITION; }
            const u64 lba = ((static_cast<u64>(cdb[1]) & 0x1F) << 16) | (static_cast<u64>(cdb[2]) << 8) | cdb[3];
            const u32 count = cdb[4] ? cdb[4] : 256u;
            if (!write_blocks(lba, count, data_out)) {
                set_sense(SENSE_ILLEGAL_REQUEST, 0x21, 0x00);
                return STATUS_CHECK_CONDITION;
            }
            return STATUS_GOOD;
        }

        case 0x2A: { // WRITE(10)
            if (cdb_len < 10) return STATUS_CHECK_CONDITION;
            if (read_only) { set_sense(SENSE_DATA_PROTECT, 0x27, 0x00); return STATUS_CHECK_CONDITION; }
            const u64 lba = (static_cast<u64>(cdb[2]) << 24) | (static_cast<u64>(cdb[3]) << 16) |
                            (static_cast<u64>(cdb[4]) << 8) | cdb[5];
            const u32 count = (static_cast<u32>(cdb[7]) << 8) | cdb[8];
            if (!count) return STATUS_GOOD;
            if (!write_blocks(lba, count, data_out)) {
                set_sense(SENSE_ILLEGAL_REQUEST, 0x21, 0x00);
                return STATUS_CHECK_CONDITION;
            }
            return STATUS_GOOD;
        }

        case 0x42: { // READ SUB-CHANNEL
            if (!is_cdrom) { set_sense(SENSE_ILLEGAL_REQUEST, 0x20, 0x00); return STATUS_CHECK_CONDITION; }
            // MMC requires a valid header when SUBQ is clear; DOS CD-ROM drivers use this small
            // request while qualifying a drive.
            data_in.assign(4, 0);
            data_in[1] = 0x15; // no current audio status
            const u32 want = (static_cast<u32>(cdb[7]) << 8) | cdb[8];
            if (want && data_in.size() > want) data_in.resize(want);
            return STATUS_GOOD;
        }

        case 0x43: { // READ TOC
            if (!is_cdrom) { set_sense(SENSE_ILLEGAL_REQUEST, 0x20, 0x00); return STATUS_CHECK_CONDITION; }
            const bool msf = (cdb[1] & 0x02) != 0;
            u8 format = cdb[2] & 0x0F;
            if (format == 0) format = (cdb[9] >> 6) & 0x03; // legacy SFF-8020 field
            const u8 start_track = cdb[6];
            if (format == 0 && start_track > 1 && start_track != 0xAA) {
                set_sense(SENSE_ILLEGAL_REQUEST, 0x24, 0x00);
                return STATUS_CHECK_CONDITION;
            }
            // The lead-out sits one past the last recorded sector, which is the block COUNT, not
            // the last valid LBA that READ CAPACITY reports.
            const u32 leadout_lba = static_cast<u32>(size_bytes / block_size);
            auto push_addr = [&](u32 lba) {
                if (msf) { // MSF counts from the 2-second lead-in
                    const u32 f = lba + 150;
                    data_in.push_back(0);
                    data_in.push_back(static_cast<u8>(f / (60 * 75)));
                    data_in.push_back(static_cast<u8>((f / 75) % 60));
                    data_in.push_back(static_cast<u8>(f % 75));
                } else {
                    data_in.push_back(static_cast<u8>(lba >> 24));
                    data_in.push_back(static_cast<u8>(lba >> 16));
                    data_in.push_back(static_cast<u8>(lba >> 8));
                    data_in.push_back(static_cast<u8>(lba));
                }
            };
            if (format == 1) { // multi-session information
                data_in.assign(8, 0);
                data_in[0] = 0;
                data_in[1] = 10; // bytes following the length field
                data_in[2] = 1; // first complete session
                data_in[3] = 1; // last complete session
                data_in[5] = 0x14; // ADR 1, control 4 = data track
                data_in[6] = 1; // first track in the last complete session
                push_addr(0);
                const u32 want = (static_cast<u32>(cdb[7]) << 8) | cdb[8];
                if (want && data_in.size() > want) data_in.resize(want);
                return STATUS_GOOD;
            }
            if (format != 0) {
                set_sense(SENSE_ILLEGAL_REQUEST, 0x24, 0x00);
                return STATUS_CHECK_CONDITION;
            }
            data_in.assign(4, 0); // header: data length, then first and last track
            data_in[2] = 1;
            data_in[3] = 1;
            if (start_track <= 1) { // track 1: data, starting at LBA 0
                data_in.push_back(0);
                data_in.push_back(0x14); // ADR 1, control 4 = data track
                data_in.push_back(1);
                data_in.push_back(0);
                push_addr(0);
            }
            data_in.push_back(0); // lead-out
            data_in.push_back(0x14);
            data_in.push_back(0xAA);
            data_in.push_back(0);
            push_addr(leadout_lba);
            const u16 len = static_cast<u16>(data_in.size() - 2);
            data_in[0] = static_cast<u8>(len >> 8);
            data_in[1] = static_cast<u8>(len & 0xFF);
            const u32 want = (static_cast<u32>(cdb[7]) << 8) | cdb[8];
            if (want && data_in.size() > want) data_in.resize(want);
            return STATUS_GOOD;
        }

        case 0xC1: { // AppleCD READ TOC
            if (!is_cdrom || ident != personality::apple || cdb_len < 10) {
                set_sense(SENSE_ILLEGAL_REQUEST, 0x20, 0x00);
                return STATUS_CHECK_CONDITION;
            }
            const u32 want = (static_cast<u32>(cdb[7]) << 8) | cdb[8];
            const u8 operation = cdb[9] & 0xC0;
            auto push_bcd_msf = [&](u32 frame) {
                const auto bcd = [](u32 value) {
                    return static_cast<u8>(((value / 10) << 4) | (value % 10));
                };
                data_in.push_back(bcd(frame / (60 * 75)));
                data_in.push_back(bcd((frame / 75) % 60));
                data_in.push_back(bcd(frame % 75));
            };
            if (operation == 0x00) {
                data_in = {1, 1, 0, 0};
            } else if (operation == 0x40) {
                push_bcd_msf(static_cast<u32>(size_bytes / 2048));
                data_in.push_back(0);
            } else if (operation == 0x80) {
                const u32 entries = want / 4;
                for (u32 i = 0; i < entries; i++) {
                    data_in.push_back(0x14);
                    push_bcd_msf(0);
                }
            } else {
                set_sense(SENSE_ILLEGAL_REQUEST, 0x24, 0x00);
                return STATUS_CHECK_CONDITION;
            }
            if (want && data_in.size() > want) data_in.resize(want);
            return STATUS_GOOD;
        }

        case 0x25: { // READ CAPACITY(10): returns the LAST valid LBA, not the count
            const u64 blocks = size_bytes / block_size;
            const u32 last = blocks ? static_cast<u32>(blocks - 1) : 0;
            data_in.assign(8, 0);
            data_in[0] = static_cast<u8>(last >> 24); data_in[1] = static_cast<u8>(last >> 16);
            data_in[2] = static_cast<u8>(last >> 8);  data_in[3] = static_cast<u8>(last);
            data_in[4] = static_cast<u8>(block_size >> 24); data_in[5] = static_cast<u8>(block_size >> 16);
            data_in[6] = static_cast<u8>(block_size >> 8);  data_in[7] = static_cast<u8>(block_size);
            return STATUS_GOOD;
        }

        case 0x1A: { // MODE SENSE(6)
            const u8 page = cdb[2] & 0x3F;
            const bool no_bd = (cdb[1] & 0x08) != 0; // DBD: caller declines block descriptors
            // Mode parameter header: length, medium type, device-specific (write protect
            // lives in bit 7), block descriptor length.
            data_in.assign(4, 0);
            data_in[1] = 0x00;
            data_in[2] = read_only ? 0x80 : 0x00;
            if (is_cdrom && !no_bd) { // CDs return one block descriptor
                data_in[3] = 8;
                const u32 blocks = static_cast<u32>(size_bytes / block_size);
                data_in.resize(12, 0);
                data_in[5] = static_cast<u8>(blocks >> 16);
                data_in[6] = static_cast<u8>(blocks >> 8);
                data_in[7] = static_cast<u8>(blocks);
                data_in[10] = static_cast<u8>(block_size >> 8);
                data_in[11] = static_cast<u8>(block_size);
            }
            if (page == 0x01 || page == 0x3F) { // read/write error recovery
                const size_t at = data_in.size();
                data_in.resize(at + 8, 0);
                data_in[at] = 0x01; data_in[at + 1] = 0x06;
            }
            if (is_cdrom && (page == 0x2A || page == 0x3F)) {
                append_cd_capabilities(data_in);
            }
            if (!is_cdrom && (page == 0x03 || page == 0x3F)) { // format device
                const size_t at = data_in.size();
                data_in.resize(at + 24, 0);
                data_in[at] = 0x03; data_in[at + 1] = 0x16;
                data_in[at + 12] = static_cast<u8>(block_size >> 8);
                data_in[at + 13] = static_cast<u8>(block_size);
            }
            if (ident == personality::apple && is_cdrom && (page == 0x30 || page == 0x3F)) {
                // The "magic Apple page": Apple's CD-ROM driver qualifies a drive by reading
                // mode page 0x30 and matching this vendor string.
                static constexpr u8 apple_magic[0x17] = {
                    0x00, 'A', 'P', 'P', 'L', 'E', ' ', 'C', 'O', 'M', 'P', 'U',
                    'T', 'E', 'R', ',', ' ', 'I', 'N', 'C', ' ', ' ', ' '
                };
                const size_t at = data_in.size();
                data_in.resize(at + 1 + sizeof(apple_magic), 0);
                data_in[at] = 0x30;
                memcpy(&data_in[at + 1], apple_magic, sizeof(apple_magic));
            }
            data_in[0] = static_cast<u8>(data_in.size() - 1);
            const u32 want = cdb[4];
            if (want && data_in.size() > want) data_in.resize(want);
            return STATUS_GOOD;
        }

        case 0x5A: { // MODE SENSE(10)
            if (cdb_len < 10) return STATUS_CHECK_CONDITION;
            const u8 page = cdb[2] & 0x3F;
            data_in.assign(8, 0);
            data_in[2] = is_cdrom ? 0x01 : 0x00;
            data_in[3] = read_only ? 0x80 : 0x00;
            // MMC drives return their page immediately after the header; the Oak driver requests
            // exactly 30 bytes for the 8-byte header plus page 2Ah.
            if (!is_cdrom && (cdb[1] & 0x08) == 0) {
                data_in[7] = 8;
                const u32 blocks = static_cast<u32>(size_bytes / block_size);
                data_in.resize(16, 0);
                data_in[9] = static_cast<u8>(blocks >> 16);
                data_in[10] = static_cast<u8>(blocks >> 8);
                data_in[11] = static_cast<u8>(blocks);
                data_in[14] = static_cast<u8>(block_size >> 8);
                data_in[15] = static_cast<u8>(block_size);
            }
            if (is_cdrom && (page == 0x2A || page == 0x3F)) {
                append_cd_capabilities(data_in);
            }
            if (ident == personality::xbox && is_cdrom && page == 0x3E && !present()) {
                set_sense(SENSE_NOT_READY, 0x3A, 0x01);
                return STATUS_CHECK_CONDITION;
            }
            if (ident == personality::xbox && is_cdrom && (page == 0x3E || page == 0x3F)) {
                // The DVD-X2 authentication page, length 18: the partition read, whether the disc
                // is an Xbox game disc, whether it has authenticated, its book type, and the
                // challenge and response.
                const size_t at = data_in.size();
                data_in.resize(at + 20, 0);
                data_in[at] = 0x3E;
                data_in[at + 1] = 18;
            }
            const u16 len = static_cast<u16>(data_in.size() - 2);
            data_in[0] = static_cast<u8>(len >> 8);
            data_in[1] = static_cast<u8>(len);
            const u32 want = (static_cast<u32>(cdb[7]) << 8) | cdb[8];
            if (want && data_in.size() > want) data_in.resize(want);
            return STATUS_GOOD;
        }

        case 0x15: { // MODE SELECT(6)
            // Mac CDs are routinely mastered in 512-byte blocks, and the Apple CD-ROM driver
            // switches the drive over with this command. Header is 4 bytes; if a block descriptor
            // follows, its last 3 bytes are the length.
            if (data_out.size() >= 12 && data_out[3] >= 8) {
                const u32 blen = (static_cast<u32>(data_out[9]) << 16) |
                                 (static_cast<u32>(data_out[10]) << 8) | data_out[11];
                if (blen == 512 || blen == 1024 || blen == 2048) block_size = blen;
            }
            return STATUS_GOOD;
        }

        case 0xCE: // AppleCD AUDIO CONTROL
            if (!is_cdrom || ident != personality::apple || cdb_len < 10) {
                set_sense(SENSE_ILLEGAL_REQUEST, 0x20, 0x00);
                return STATUS_CHECK_CONDITION;
            }
            return STATUS_GOOD;

        case 0xAD: { // READ DVD STRUCTURE
            if (ident == personality::xbox360 && cdb_len >= 12) {
                const u8 format = cdb[7];
                if (format != 0x00 || cdb[6] != 0) {
                    report_unmodelled("SCSI device", "READ DVD STRUCTURE: a format or layer not modelled (only format 0, layer 0): "
                                                     "ILLEGAL REQUEST (by format)", format);
                    set_sense(SENSE_ILLEGAL_REQUEST, 0x24, 0x00); // INVALID FIELD IN CDB
                    return STATUS_CHECK_CONDITION;
                }
                // Format 0, the physical format information (MMC; ECMA-267's layer descriptor): a
                // pressed dual-layer DVD-ROM read through opposite track paths, as a game disc. The
                // 1888 kernel checks the layer type (byte 2's low nibble, 1: embossed) and the layer
                // count (0x800628B0). The data area from PSN 30000h. Layer 0 holds the format's layer break:
                // XGD2's 1,913,760 sectors and XGD3's 2,133,520 for images of their sizes (3,827,488 and
                // 4,267,015 sectors; burning guides' values for each format). A game may check it: Dragon's
                // Dogma (XGD3) reads this structure at start and showed "This disc is unreadable" when the
                // layers were split evenly (its break 12 sectors short). Other sizes: split evenly, inferred.
                const u32 sectors = static_cast<u32>(size_bytes / 2048);
                u32 layer0 = (sectors + 1) / 2;
                if (sectors == 3827488) layer0 = 1913760;
                else if (sectors == 4267015) layer0 = 2133520;
                else
                    report_unmodelled("SCSI device", "READ DVD STRUCTURE's physical format: a disc of no known Xbox 360 format's size, "
                                                     "its layers split evenly (inferred)", sectors);
                const u32 end0 = 0x030000 + layer0 - 1, end = ((~end0) & 0xffffff) + (sectors - layer0) - 1;
                data_in.assign(4 + 2048, 0);
                data_in[0] = 0x08, data_in[1] = 0x02; // 2050 bytes follow the length
                u8 *d = &data_in[4];
                d[0] = 0x01; // DVD-ROM, part version 1
                d[1] = 0x02; // 120 mm, 10.08 Mbit/s
                d[2] = 0x31; // two layers, opposite track path, embossed
                d[3] = 0x10; // 0.293 um a bit (dual layer), 0.74 um tracks
                const auto put24 = [](u8 *at, u32 v) { at[0] = u8(v >> 16), at[1] = u8(v >> 8), at[2] = u8(v); };
                put24(d + 5, 0x030000);
                put24(d + 9, end);
                put24(d + 13, end0);
                const u32 want = (static_cast<u32>(cdb[8]) << 8) | cdb[9];
                if (data_in.size() > want) data_in.resize(want);
                return STATUS_GOOD;
            }
            if (!dvd_video || cdb_len < 12) {
                report_unmodelled("SCSI device", "a command no drive model here answers: ILLEGAL REQUEST, invalid operation code (by opcode)", cdb[0]);
                set_sense(SENSE_ILLEGAL_REQUEST, 0x20, 0x00); // invalid command operation code
                return STATUS_CHECK_CONDITION;
            }
            // MMC (Mt. Fuji) format 00h, physical format information, and 01h, copyright information; from the
            // specification, not read from the Xbox's drive. A single-layer DVD-ROM whose data area starts at
            // physical sector 30000h; its copy protection CSS when its VOB sectors are scrambled, none when not, and
            // its regions as its VIDEO_TS.IFO gives them.
            const u8 format = cdb[7];
            const u32 want = (static_cast<u32>(cdb[8]) << 8) | cdb[9];
            if (format == 0x00) {
                if (cdb[6] != 0) {
                    set_sense(SENSE_ILLEGAL_REQUEST, 0x24, 0x00); // invalid field in CDB: no second layer
                    return STATUS_CHECK_CONDITION;
                }
                data_in.assign(4 + 2048, 0);
                data_in[0] = 0x08; data_in[1] = 0x02;   // 2050 bytes follow the length
                data_in[4] = 0x01;                      // book type DVD-ROM, part version 1
                data_in[5] = 0x02;                      // 120 mm, maximum rate 10.08 Mb/s
                data_in[6] = 0x01;                      // one layer, parallel track path, embossed
                data_in[7] = 0x00;                      // 0.267 um/bit, 0.74 um/track
                const u32 first = 0x30000, last = first + static_cast<u32>(size_bytes / 2048) - 1;
                data_in[9] = static_cast<u8>(first >> 16);
                data_in[13] = static_cast<u8>(last >> 16); data_in[14] = static_cast<u8>(last >> 8); data_in[15] = static_cast<u8>(last);
            } else if (format == 0x01) {
                data_in.assign(8, 0);
                data_in[1] = 0x06;                      // 6 bytes follow the length
                data_in[4] = dvd_video_scrambled ? 0x01 : 0x00; // copy protection system: CSS/CPPM, or none
                data_in[5] = dvd_video_regions;         // region management: a bit set per excluded region
            } else {
                set_sense(SENSE_ILLEGAL_REQUEST, 0x24, 0x00); // invalid field in CDB
                return STATUS_CHECK_CONDITION;
            }
            if (want && data_in.size() > want) data_in.resize(want);
            return STATUS_GOOD;
        }

        case 0xA4: { // REPORT KEY
            if (!dvd_video || cdb_len < 12) {
                report_unmodelled("SCSI device", "a command no drive model here answers: ILLEGAL REQUEST, invalid operation code (by opcode)", cdb[0]);
                set_sense(SENSE_ILLEGAL_REQUEST, 0x20, 0x00); // invalid command operation code
                return STATUS_CHECK_CONDITION;
            }
            // MMC (Mt. Fuji) key format 08h, the RPC state; from the specification, not read from the Xbox's drive: a
            // drive with no region set and its changes left, that does not enforce region playback control.
            // Format 3Fh invalidates an authentication grant ID: there is none to keep, so it always succeeds. The CSS
            // key exchange's formats (AGID, challenge, KEY1, title key, ASF) fail on a scrambled disc with
            // COPY PROTECTION KEY EXCHANGE FAILURE - AUTHENTICATION FAILURE (6F/00), as a drive whose authentication
            // cannot complete reports, and with INVALID FIELD IN CDB on a disc without CSS.
            const u32 want = (static_cast<u32>(cdb[8]) << 8) | cdb[9];
            const u8 key_format = cdb[10] & 0x3F;
            if (key_format == 0x3F) return STATUS_GOOD;
            if (key_format != 0x08) {
                if (dvd_video_scrambled) set_sense(SENSE_ILLEGAL_REQUEST, 0x6F, 0x00);
                else set_sense(SENSE_ILLEGAL_REQUEST, 0x24, 0x00);
                return STATUS_CHECK_CONDITION;
            }
            data_in.assign(8, 0);
            data_in[1] = 0x06;                          // 6 bytes follow the length
            data_in[4] = 0x00 << 6 | 4 << 3 | 5;        // no drive region setting, 4 vendor resets, 5 user changes
            data_in[5] = 0xFF;                          // region mask
            data_in[6] = 0x00;                          // RPC scheme: the drive does not enforce region playback
            if (want && data_in.size() > want) data_in.resize(want);
            return STATUS_GOOD;
        }

        case 0xA3: { // SEND KEY
            if (!dvd_video || cdb_len < 12) {
                report_unmodelled("SCSI device", "a command no drive model here answers: ILLEGAL REQUEST, invalid operation code (by opcode)", cdb[0]);
                set_sense(SENSE_ILLEGAL_REQUEST, 0x20, 0x00); // invalid command operation code
                return STATUS_CHECK_CONDITION;
            }
            // MMC (Mt. Fuji): the host's challenge and KEY2 of the CSS key exchange, and a region setting; as REPORT KEY's
            // exchange, they fail with 6F/00 on a scrambled disc and INVALID FIELD IN CDB on a disc without CSS.
            if (dvd_video_scrambled) set_sense(SENSE_ILLEGAL_REQUEST, 0x6F, 0x00);
            else set_sense(SENSE_ILLEGAL_REQUEST, 0x24, 0x00);
            return STATUS_CHECK_CONDITION;
        }

        case 0x1B: // START/STOP UNIT
        case 0x1E: // PREVENT/ALLOW MEDIUM REMOVAL
        case 0x2F: // VERIFY
        case 0x35: // SYNCHRONIZE CACHE
            return STATUS_GOOD;

        default:
            // What a drive without the command answers; whether the drive being emulated has it is
            // not known here, so it is said.
            report_unmodelled("SCSI device", "a command no drive model here answers: ILLEGAL REQUEST, invalid operation code (by opcode)", cdb[0]);
            set_sense(SENSE_ILLEGAL_REQUEST, 0x20, 0x00); // invalid command operation code
            return STATUS_CHECK_CONDITION;
    }
}

} // namespace SCSI
