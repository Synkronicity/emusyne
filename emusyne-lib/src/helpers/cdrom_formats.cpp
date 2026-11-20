#include <cstdio>
#include <cstring>
#include <cassert>
#include "cdrom_formats.h"

// DC GD-ROM TOC: 102 little-endian u32 entries. Each = [|adr, fad>>16, fad>>8, fad ].
// to[track-1] = per-track start FAD; to[99]/to[100] = first/last track;
// to[101] = lead-out start FAD. Empty slots stay 0xFFFFFFFF.
void CDROM_DISC::build_gdrom_toc(GDROM_TOC &toc, GDROM_AREA area, multi_file_set &mfs) {
    auto pack = [](u8 ctrl, u32 fad) -> u32 {
        u8 p[4] = {static_cast<u8>((ctrl << 4) | 1), // adr = 1
                    static_cast<u8>(fad >> 16),
                    static_cast<u8>(fad >> 8),
                    static_cast<u8>(fad)};
        u32 v;
        memcpy(&v, p, 4);
        return v;
    };

    u32 *to = reinterpret_cast<u32 *>(toc.data);
    memset(toc.data, 0xFF, sizeof(toc.data));

    i32 first_no = -1, last_no = -1;
    u8 first_ctrl = 0x04, last_ctrl = 0x04;
    u32 leadout_fad = 0;

    for (auto &t : tracks) {
        if (t.area != area)
            continue;

        u8 ctrl = (t.mode == CDMODE_AUDIO) ? 0x00 : 0x04;
        if (t.track_no >= 1 && t.track_no <= 99)
            to[t.track_no - 1] = pack(ctrl, t.idx1_lba);

        if (first_no < 0 || t.track_no < first_no) { first_no = t.track_no; first_ctrl = ctrl; }
        if (t.track_no > last_no) { last_no = t.track_no; last_ctrl = ctrl; }

        u32 data_sectors;
        if (t.num_sectors) {
            data_sectors = t.num_sectors;
        } else {
            read_file_buf &f = mfs.files[t.file_index];
            u32 file_sectors = static_cast<u32>(f.buf.size / t.sector_size);
            data_sectors = (file_sectors > t.file_lba) ? (file_sectors - t.file_lba) : file_sectors;
        }
        u32 end = t.idx1_lba + data_sectors;
        if (end > leadout_fad)
            leadout_fad = end;
    }

    if (first_no < 0)
        return;

    to[99] = pack(first_ctrl, static_cast<u32>(first_no) << 16);
    to[100] = pack(last_ctrl, static_cast<u32>(last_no) << 16);
    to[101] = pack(0x04, leadout_fad);
}

static inline u32 msf_to_lba(u32 m, u32 s, u32 f) {
    return m * 60 * 75 + s * 75 + f;
}

u32 CDROM_DISC::num_sessions() const {
    u32 n = 0;
    for (const auto &t : tracks) if (static_cast<u32>(t.session) > n) n = static_cast<u32>(t.session);
    return n ? n : 1;
}

void CDROM_DISC::session_info(u32 session, i32 &first_track, u32 &start_fad) const {
    first_track = 0;
    start_fad = 0;
    bool found = false;
    for (const auto &t : tracks) {
        if (static_cast<u32>(t.session) != session) continue;
        if (!found || t.track_no < first_track) first_track = t.track_no;
        if (!found || t.idx1_lba < start_fad) start_fad = t.idx1_lba;
        found = true;
    }
}

// The disc-format nibble the GD-ROM drive reports to the BIOS. A high-density area means a real
// GD-ROM.
void CDROM_DISC::compute_disc_meta() {
    bool high = false, m1 = false, m2 = false, da = false;
    for (const auto &t : tracks) {
        if (t.area == GD_AREA_HIGH) high = true;
        switch (t.mode) { case CDMODE_MODE1: m1 = true; break; case CDMODE_MODE2: m2 = true; break; default: da = true; break; }
    }
    if (high) disc_format = 8; // GD-ROM
    else if (m2) disc_format = 2; // CD-ROM XA
    else if (m1 && da) disc_format = 3; // CD-Extra
    else if (m1) disc_format = 1; // CD-ROM
    else disc_format = 0; // CD-DA

    // Multisession CD, MIL-CD self-boot / Enhanced-CD: a data track that follows audio track(s) starts
    // a second session. GD-ROMs carry area-based sessions, low=1, high=2. The BIOS boots the LAST
    // session's data track via REQ_SES. A .cdi carries real per-session markers.
    u32 parser_sessions = 0;
    for (const auto &t : tracks) if (static_cast<u32>(t.session) > parser_sessions) parser_sessions = t.session;
    if (!high && parser_sessions <= 1) {
        bool seen_audio = false; i32 sess = 1;
        for (auto &t : tracks) {
            bool is_audio = (t.mode == CDMODE_AUDIO);
            if (!is_audio && seen_audio && sess == 1) sess = 2;
            t.session = sess;
            if (is_audio) seen_audio = true;
        }
    }
}

// A compacted CD-R rip, e.g. a redump CHD, tracks stored back-to-back with no inter-session gap,
// places the MIL-CD data track right after the audio track, but the ISO9660 filesystem inside it
// addresses its files by ABSOLUTE disc LBA, as if the track sat at its true high FAD after the
// ~11k-sector session gap. The BIOS reads the PVD at data_start+16, gets the root-directory extent
// LBA, and reads it at that ABSOLUTE fad.
void CDROM_DISC::reconstruct_multisession() {
    mil_bias = mil_lo = mil_hi = 0;
    if (disc_format == 8) return;

    // A MIL-CD self-boot disc carries the DC IP.BIN magic "SEGA SEGAKATANA" in the LAST session's
    // data track, at its start. Non-boot data CDs, no magic: BIOS plays them as an audio/data CD.
    auto user_off = [](const CDROM_cue_track &t) -> u32 {
        return (t.mode == CDMODE_MODE2) ? 24 : (t.sector_size == 2048 ? 0 : 16);
    };
    CDROM_cue_track *bt = nullptr; u32 bt_uoff = 0;
    for (auto &t : tracks) {
        if (t.mode == CDMODE_AUDIO) continue;
        u8 *s = ptr_to_data_abs(t.idx1_lba);
        if (!s) continue;
        for (u32 cand : {user_off(t), 0u, 16u, 24u}) // MODE2=24, cooked=0, MODE1-raw=16
            if (memcmp(s + cand, "SEGA SEGAKATANA", 15) == 0) {
                if (!bt || t.idx1_lba >= bt->idx1_lba) { bt = &t; bt_uoff = cand; } // highest FAD = last session
                break;
            }
    }
    if (!bt) return;

    // The BIOS boots the last session via REQ_SES; if the boot track is already first on the disc,
    // the BIOS boots it directly.
    u32 base = bt->idx1_lba;
    bool has_before = false;
    for (const auto &t : tracks) if (t.idx1_lba < base) has_before = true;
    if (has_before)
        for (auto &t : tracks) t.session = (t.idx1_lba < base) ? 1 : 2;

    u8 *pvd = ptr_to_data_abs(base + 16); if (!pvd) return; // ISO PVD at volume LBA 16
    u8 *u = pvd + bt_uoff;
    if (u[0] != 1 || memcmp(u + 1, "CD001", 5) != 0) return;
    u32 root_lba = u[158] | (u[159] << 8) | (u[160] << 16) | (u[161] << 24); // both-endian dword at +158
    u32 root_phys = 0; // the root-dir sector: its "." self-entry extent == root_lba
    for (u32 f = base + 17; f <= base + 64; f++) {
        u8 *s = ptr_to_data_abs(f); if (!s) break; u8 *su = s + bt_uoff;
        u32 rec_lba = su[2] | (su[3] << 8) | (su[4] << 16) | (su[5] << 24);
        if (su[0] >= 34 && su[32] == 1 && su[33] == 0 && rec_lba == root_lba) { root_phys = f; break; }
    }
    if (!root_phys || root_lba + CD::LEAD_IN_LBA <= root_phys) return;
    u32 bias = (root_lba + CD::LEAD_IN_LBA) - root_phys;
    u32 phys_lo = base, phys_hi = end_of_last_track + 1;
    for (auto &t : tracks) if (t.idx1_lba >= base) { t.idx0_lba += bias; t.idx1_lba += bias; }
    mil_bias = bias;
    mil_lo = phys_lo + bias;
    mil_hi = phys_hi + bias;
    end_of_last_track = phys_hi - 1 + bias;
    printf("\n[MIL-CD] relocated boot session by +%u (compact %u -> logical %u)", bias, base, base + bias);
}

u8 *CDROM_DISC::ptr_to_data_abs(u32 lba) {
    lba = phys_lba(lba);
    if (reader.active()) return const_cast<u8 *>(reader.read_blocking(reader.ctx, lba));
    u64 offset = static_cast<u64>(lba) * 2352;
    if (offset >= data.sz) {
        printf("\nBAD DATA REQ %d", lba);
        return nullptr;
    }
    return data.ptr + offset;
}

const u8 *CDROM_DISC::try_sector(u32 fad, bool &pending) {
    if (reader.active()) {
        const u8 *p = reader.poll_read_done(reader.ctx, phys_lba(fad));
        pending = !p;
        return p;
    }
    pending = false;
    return ptr_to_data_abs(fad);
}

void CDROM_DISC::prefetch(u32 fad, u32 count) {
    if (reader.active()) reader.request_read(reader.ctx, phys_lba(fad), count);
}

u8 *CDROM_DISC::ptr_to_data_logical(u32 lba) {
    return ptr_to_data_abs(CD::logical_to_abs_lba(lba));
}

u8 *CDROM_DISC::ptr_to_data(u32 lba) {
    return ptr_to_data_abs(lba);
}

bool CDROM_DISC::build_single_file_disc(multi_file_set &mfs) {
    valid = false;
    tracks.clear();

    if (mfs.disc_toc.empty() || (!reader.active() && !mfs.has_disc_image && mfs.files.empty()))
        return false;

    u32 img_sectors = (reader.active() || mfs.has_disc_image) ? 0
                    : static_cast<u32>(mfs.files[0].buf.size / 2352);

    bool is_gdrom = false;
    for (const auto &d : mfs.disc_toc) if (d.area == GD_AREA_HIGH) { is_gdrom = true; break; }

    for (const auto &d : mfs.disc_toc) {
        CDROM_cue_track t{};
        t.track_no = d.track_no;
        t.mode = static_cast<CDROM_TRACK_MODE>(d.mode);
        t.file_index = 0;
        t.sector_size = d.stored_sector_size; // 2048 = cooked; 2352 = raw
        t.file_lba = d.idx1_file_lba;
        if (is_gdrom) {
            t.area = static_cast<GDROM_AREA>(d.area);
            t.idx1_lba = d.disc_fad;
            t.idx0_lba = d.disc_fad;
            t.num_sectors = d.data_frames;
        } else {
            t.area = GD_AREA_LOW;
            t.idx1_lba = 150 + d.idx1_file_lba;
            t.idx0_lba = 150 + d.idx0_file_lba;
            if (reader.active()) t.num_sectors = d.data_frames;
        }
        t.session = (t.area == GD_AREA_HIGH) ? 2 : 1;
        tracks.push_back(t);
    }
    num_tracks = static_cast<u32>(tracks.size());

    if (is_gdrom) {
        u32 max_fad = 150;
        for (const auto &t : tracks) {
            u32 end = t.idx1_lba + t.num_sectors;
            if (end > max_fad) max_fad = end;
        }
        end_of_last_track = max_fad - 1;
        if (reader.active()) {
        } else if (mfs.has_disc_image) {
            data.steal(mfs.disc_image);
            mfs.has_disc_image = false;
        } else {
            u64 total_size = static_cast<u64>(max_fad) * 2352;
            if (total_size < 74ull * 60 * 75 * 2352) total_size = 74ull * 60 * 75 * 2352;
            data.allocate(total_size);
            data.clear();
            read_file_buf &img = mfs.files[0];
            for (const auto &t : tracks) {
                if (t.file_lba >= img_sectors) continue;
                u32 n = t.num_sectors;
                if (t.file_lba + n > img_sectors) n = img_sectors - t.file_lba;
                memcpy(data.ptr + static_cast<u64>(t.idx1_lba) * 2352,
                       static_cast<u8 *>(img.buf.ptr) + static_cast<u64>(t.file_lba) * 2352,
                       static_cast<u64>(n) * 2352);
            }
        }
    } else if (reader.active()) {
        u32 last = 150;
        for (const auto &t : tracks) { u32 e = t.idx1_lba + t.num_sectors; if (e > last) last = e; }
        end_of_last_track = last - 1;
    } else {
        read_file_buf &img = mfs.files[0];
        u32 total_size = 74 * 60 * 75 * 2352;
        data.allocate(total_size);
        data.clear();

        u8 *dst = data.ptr + 150 * 2352;
        u32 copy_bytes = static_cast<u32>(img.buf.size);
        u32 avail = total_size - 150 * 2352;
        if (copy_bytes > avail) copy_bytes = avail;
        memcpy(dst, static_cast<u8 *>(img.buf.ptr), copy_bytes);

        end_of_last_track = 150 + img_sectors - 1;
    }

    compute_disc_meta();
    reconstruct_multisession();
    build_gdrom_toc(gdrom_toc[0], GD_AREA_LOW, mfs);
    build_gdrom_toc(gdrom_toc[1], GD_AREA_HIGH, mfs);

    valid = true;
    return true;
}

// A bare 2048-byte-sector data image, .iso / .toast: one cooked MODE1 track.
bool CDROM_DISC::parse_iso(multi_file_set &mfs) {
    valid = false;

    if (!mfs.disc_toc.empty())
        return build_single_file_disc(mfs);

    if (mfs.files.empty())
        return false;
    read_file_buf &img = mfs.files[0];
    if (img.buf.size == 0 || (img.buf.size % 2048) != 0)
        return false;
    const u32 n = static_cast<u32>(img.buf.size / 2048);

    tracks.clear();
    CDROM_cue_track t{};
    t.track_no = 1;
    t.mode = CDMODE_MODE1;
    t.sector_size = 2048; // cooked
    t.file_index = 0;
    t.file_lba = 0;
    t.idx0_lba = t.idx1_lba = 150;
    t.num_sectors = n;
    tracks.push_back(t);
    num_tracks = 1;

    data.allocate(static_cast<size_t>(150 + n) * 2352);
    data.clear();
    const u8 *src = static_cast<const u8 *>(img.buf.ptr);
    for (u32 i = 0; i < n; i++)
        memcpy(data.ptr + static_cast<size_t>(150 + i) * 2352, src + static_cast<size_t>(i) * 2048, 2048);
    end_of_last_track = 150 + n - 1;

    compute_disc_meta();
    build_gdrom_toc(gdrom_toc[0], GD_AREA_LOW, mfs);
    build_gdrom_toc(gdrom_toc[1], GD_AREA_HIGH, mfs);
    valid = true;
    return true;
}

bool CDROM_DISC::parse_cue(multi_file_set &mfs) {
    valid = false;

    if (!mfs.disc_toc.empty())
        return build_single_file_disc(mfs);

    if (mfs.files.empty())
        return false;

    i32 cue_index = -1;
    for (size_t i = 0; i < mfs.files.size(); i++) {
        const char *n = mfs.files[i].name;
        if (strstr(n, ".cue") || strstr(n, ".CUE")) {
            cue_index = static_cast<i32>(i);
            break;
        }
    }
    if (cue_index < 0)
        return false;

    const char *cue = static_cast<const char *>(mfs.files[cue_index].buf.ptr);
    size_t cue_sz = mfs.files[cue_index].buf.size;

    i32 current_file = -1;
    CDROM_cue_track *current_track = nullptr;
    i32 high_density_first_idx = -1;

    const char *p = cue;
    const char *end = cue + cue_sz;

    auto next_line = [&](char *out, size_t out_sz) -> bool {
        if (p >= end)
            return false;

        while (p < end && (*p == '\n' || *p == '\r'))
            p++;

        if (p >= end)
            return false;

        while (p < end && (*p == ' ' || *p == '\t'))
            p++;

        size_t i = 0;
        while (p < end && *p != '\n' && *p != '\r') {
            if (i + 1 < out_sz)
                out[i++] = *p;
            p++;
        }
        out[i] = 0;

        return true;
    };

    char line[512];

    while (next_line(line, sizeof(line))) {
        if (!line[0]) continue;
        if (!strncmp(line, "REM", 3) && (strstr(line, "HIGH-DENSITY") || strstr(line, "HIGH DENSITY"))) {
            if (high_density_first_idx < 0) high_density_first_idx = static_cast<i32>(tracks.size());
            continue;
        }
        if (!strncmp(line, "FILE", 4)) {
            char fname[256]{};
            if (sscanf(line, R"(FILE "%255[^"]")", fname) == 1) {
                for (size_t i = 0; i < mfs.files.size(); i++) {
                    if (!strcmp(mfs.files[i].name, fname)) {
                        current_file = static_cast<i32>(i);
                        break;
                    }
                }
            }
        }

        else if (!strncmp(line, "TRACK", 5)) {
            i32 num{};
            char mode[64]{};

            if (sscanf(line, "TRACK %d %63s", &num, mode) == 2) {
                tracks.push_back({});
                current_track = &tracks.back();
                current_track->track_no = num;
                current_track->file_index = current_file;

                if (!strcmp(mode, "AUDIO")) {
                    current_track->mode = CDMODE_AUDIO;
                    current_track->sector_size = 2352;
                } else if (!strcmp(mode, "MODE1/2352")) {
                    current_track->mode = CDMODE_MODE1;
                    current_track->sector_size = 2352;
                } else if (!strcmp(mode, "MODE2/2352")) {
                    current_track->mode = CDMODE_MODE2;
                    current_track->sector_size = 2352;
                } else if (!strcmp(mode, "MODE1/2048")) {
                    current_track->mode = CDMODE_MODE1;
                    current_track->sector_size = 2048;
                } else if (!strcmp(mode, "MODE2/2048")) {
                    current_track->mode = CDMODE_MODE2;
                    current_track->sector_size = 2048;
                } else if (!strcmp(mode, "MODE2/2336")) {
                    current_track->mode = CDMODE_MODE2;
                    current_track->sector_size = 2336;
                } else {
                    printf("\nWARN UNKNOWN MODE TYPE: %s", mode);
                }
            }
        }

        else if (!strncmp(line, "INDEX 00", 8) && current_track) {
            u32 m{}, s{}, f{};
            if (sscanf(line, "INDEX 00 %u:%u:%u", &m, &s, &f) == 3) {
                current_track->pregap_lba += msf_to_lba(m, s, f);
            }
        }

        else if (!strncmp(line, "INDEX 01", 8) && current_track) {
            u32 m{}, s{}, f{};
            if (sscanf(line, "INDEX 01 %u:%u:%u", &m, &s, &f) == 3) {
                current_track->file_lba = msf_to_lba(m, s, f);
            }
        }
        else if (!strncmp(line, "PREGAP", 6) && current_track) {
            u32 m{}, s{}, f{};
            if (sscanf(line, "PREGAP %u:%u:%u", &m, &s, &f) == 3) {
                current_track->pregap_lba += msf_to_lba(m, s, f);
            }
        }
    }
    if (tracks.empty())
        return false;

    num_tracks = tracks.size();

    for (const auto &t : tracks) {
        if (t.file_index < 0 || static_cast<size_t>(t.file_index) >= mfs.files.size()) {
            printf("\nparse_cue: track %d references an unloaded file (file_index %d, %zu files) -- aborting",
                   t.track_no, t.file_index, mfs.files.size());
            return false;
        }
    }

    bool single_file = !tracks.empty();
    if (single_file && tracks.size() > 1) {
        i32 first_fi = tracks[0].file_index;
        for (size_t i = 1; i < tracks.size(); i++) {
            if (tracks[i].file_index != first_fi) {
                single_file = false;
                break;
            }
        }
    }

    bool is_gdrom = (high_density_first_idx >= 0);
    u32 cur_lba = 150;

    if (single_file) {
        for (size_t i = 0; i < tracks.size(); i++) {
            CDROM_cue_track &t = tracks[i];
            if (is_gdrom)
                t.area = (static_cast<i32>(i) >= high_density_first_idx) ? GD_AREA_HIGH : GD_AREA_LOW;
            t.session = (t.area == GD_AREA_HIGH) ? 2 : 1;
            t.idx1_lba = 150 + t.file_lba;
            t.idx0_lba = (t.pregap_lba > 0) ? (150 + t.pregap_lba) : t.idx1_lba;
        }
        if (!tracks.empty()) {
            read_file_buf &f0 = mfs.files[tracks[0].file_index];
            u32 total_file_sectors = static_cast<u32>(f0.buf.size / 2352);
            end_of_last_track = 150 + total_file_sectors - 1;
            cur_lba = 150 + total_file_sectors;
        }
    } else {
        for (size_t i = 0; i < tracks.size(); i++) {
            CDROM_cue_track &t = tracks[i];

            if (is_gdrom && static_cast<i32>(i) == high_density_first_idx)
                cur_lba = 45000 + 150;
            if (is_gdrom)
                t.area = (static_cast<i32>(i) >= high_density_first_idx) ? GD_AREA_HIGH : GD_AREA_LOW;
            t.session = (t.area == GD_AREA_HIGH) ? 2 : 1;

            t.idx0_lba = cur_lba;
            t.idx1_lba = cur_lba + t.pregap_lba + t.file_lba;

            read_file_buf &f = mfs.files[t.file_index];
            u32 file_sectors = static_cast<u32>(f.buf.size / t.sector_size);

            u32 next_file_lba = file_sectors;
            if (i + 1 < tracks.size() &&
                tracks[i + 1].file_index == t.file_index) {
                next_file_lba = tracks[i + 1].file_lba;
            }

            u32 data_sectors = next_file_lba - t.file_lba;
            cur_lba = t.idx1_lba + data_sectors;
        }
        end_of_last_track = cur_lba - 1;
    }

    u32 total_size = (end_of_last_track + 1) * 2352;
    if (total_size < 74 * 60 * 75 * 2352) total_size = 74 * 60 * 75 * 2352;
    data.allocate(total_size);
    data.clear();

    if (single_file && !tracks.empty()) {
        read_file_buf &f0 = mfs.files[tracks[0].file_index];
        u8 *dst = data.ptr + 150 * 2352;
        u32 copy_bytes = static_cast<u32>(f0.buf.size);
        u32 avail = total_size - 150 * 2352;
        if (copy_bytes > avail) copy_bytes = avail;
        memcpy(dst, static_cast<u8 *>(f0.buf.ptr), copy_bytes);
    } else {
        for (auto &t : tracks) {
            read_file_buf &f = mfs.files[t.file_index];
            u8 *dst = data.ptr + t.idx1_lba * 2352;
            u8 *src = static_cast<u8 *>(f.buf.ptr) + t.file_lba * t.sector_size;

            u32 file_sectors = static_cast<u32>(f.buf.size / t.sector_size);
            u32 copy_sectors = file_sectors - t.file_lba;

            if (t.sector_size == 2352) {
                memcpy(dst, src, copy_sectors * 2352);
            } else {
                for (u32 s = 0; s < copy_sectors; s++) {
                    memset(dst, 0, 2352);
                    u32 data_len = (t.sector_size >= 2048) ? 2048 : t.sector_size;
                    memcpy(dst + 16, src, data_len);
                    dst += 2352;
                    src += t.sector_size;
                }
            }
        }
    }

    if (is_gdrom) {
        build_gdrom_toc(gdrom_toc[0], GD_AREA_LOW, mfs);
        build_gdrom_toc(gdrom_toc[1], GD_AREA_HIGH, mfs);
    }

    compute_disc_meta();
    valid = true;
    return true;
}


bool CDROM_DISC::parse_gdi(multi_file_set &mfs) {
    valid = false;
    tracks.clear();

    if (mfs.files.empty())
        return false;

    i32 gdi_index = -1;
    for (size_t i = 0; i < mfs.files.size(); i++) {
        const char *n = mfs.files[i].name;
        if (strstr(n, ".gdi") || strstr(n, ".GDI")) {
            gdi_index = static_cast<i32>(i);
            break;
        }
    }
    if (gdi_index < 0)
        return false;

    const char *gdi = static_cast<const char *>(mfs.files[gdi_index].buf.ptr);
    size_t gdi_sz = mfs.files[gdi_index].buf.size;

    const char *p = gdi;
    const char *end = gdi + gdi_sz;

    auto next_line = [&](char *out, size_t out_sz) -> bool {
        if (p >= end) return false;
        while (p < end && (*p == '\n' || *p == '\r')) p++;
        if (p >= end) return false;

        size_t i = 0;
        while (p < end && *p != '\n' && *p != '\r') {
            if (i + 1 < out_sz)
                out[i++] = *p;
            p++;
        }
        out[i] = 0;
        return true;
    };

    char line[512]{};

    if (!next_line(line, sizeof(line)))
        return false;

    while (next_line(line, sizeof(line))) {
        if (!line[0])
            continue;
        i32 track_no{};
        u32 start_lba{};
        i32 type{};
        i32 sector_size{};
        char fname[256]{};
        u32 file_offset{};

        i32 consumed = 0;
        if (sscanf(line, "%d %u %d %d %n", &track_no, &start_lba, &type, &sector_size, &consumed) < 4 || consumed == 0)
            continue;
        const char *q = line + consumed;
        while (*q == ' ' || *q == '\t') q++;
        size_t fi = 0;
        if (*q == '"') {
            for (q++; *q && *q != '"' && fi + 1 < sizeof(fname);) fname[fi++] = *q++;
            if (*q == '"') q++;
        } else {
            for (; *q && *q != ' ' && *q != '\t' && fi + 1 < sizeof(fname);) fname[fi++] = *q++;
        }
        fname[fi] = 0;
        if (!fname[0] || sscanf(q, " %u", &file_offset) != 1)
            continue;


        i32 file_index = -1;
        for (size_t i = 0; i < mfs.files.size(); i++) {
            if (!strcmp(mfs.files[i].name, fname)) {
                file_index = static_cast<i32>(i);
                break;
            }
        }
        if (file_index < 0)
            return false;

        tracks.push_back({});
        CDROM_cue_track &t = tracks.back();

        t.track_no = track_no;
        t.file_index = file_index;
        t.idx0_lba = start_lba + 150;
        t.idx1_lba = start_lba + 150;
        t.file_lba = file_offset / sector_size;
        t.pregap_lba = 0;
        t.sector_size = sector_size; // bytes/sector as declared by the GDI, 2352 raw, 2048 cooked

        if (type == 0)
            t.mode = CDMODE_AUDIO;
        else
            t.mode = CDMODE_MODE1;

        t.area = (start_lba >= 45000)
                   ? GD_AREA_HIGH
                   : GD_AREA_LOW;
        t.session = (t.area == GD_AREA_HIGH) ? 2 : 1; // GD-ROM: low-density = session 1, high-density = session 2
    }

    if (tracks.empty())
        return false;

    num_tracks = static_cast<u32>(tracks.size());

    u32 max_lba = 0;

    for (auto &t : tracks) {
        read_file_buf &f = mfs.files[t.file_index];

        u32 sector_size = t.sector_size;

        u32 sectors = static_cast<u32>(f.buf.size / sector_size);
        u32 end_lba = t.idx1_lba + sectors;

        if (end_lba > max_lba)
            max_lba = end_lba;
    }

    end_of_last_track = max_lba - 1;

    u32 total_size = max_lba * 2352;
    data.allocate(total_size);
    data.clear();

    for (auto &t : tracks) {
        read_file_buf &f = mfs.files[t.file_index];

        u32 sector_size = t.sector_size;

        u32 sectors = static_cast<u32>(f.buf.size / sector_size);

        u8 *src = static_cast<u8 *>(f.buf.ptr) + t.file_lba * sector_size;
        u8 *dst = data.ptr + t.idx1_lba * 2352;

        for (u32 i = 0; i < sectors; i++) {
            if (sector_size == 2352) {
                memcpy(dst, src, 2352);
            } else {
                memset(dst, 0, 2352);
                memcpy(dst + 16, src, 2048);
            }
            src += sector_size;
            dst += 2352;
        }
    }
    compute_disc_meta();
    build_gdrom_toc(gdrom_toc[0], GD_AREA_LOW, mfs);
    build_gdrom_toc(gdrom_toc[1], GD_AREA_HIGH, mfs);
    valid = true;
    return true;
}

bool CDROM_DISC::parse_cdi(multi_file_set &mfs) {
    valid = false;
    tracks.clear();
    if (mfs.files.empty()) return false;

    i32 ci = -1;
    for (size_t i = 0; i < mfs.files.size(); i++)
        if (strstr(mfs.files[i].name, ".cdi") || strstr(mfs.files[i].name, ".CDI")) { ci = static_cast<i32>(i); break; }
    if (ci < 0) ci = 0;

    const u8 *buf = static_cast<const u8 *>(mfs.files[ci].buf.ptr);
    const u64 sz = mfs.files[ci].buf.size;
    if (!buf || sz < 16) return false;

    auto rd32 = [&](u64 p) -> u32 { u32 v; memcpy(&v, buf + p, 4); return v; };
    auto rd16 = [&](u64 p) -> u16 { u16 v; memcpy(&v, buf + p, 2); return v; };

    static constexpr u32 CDI_V2 = 0x80000004, CDI_V3 = 0x80000005, CDI_V35 = 0x80000006;
    const u32 version = rd32(sz - 8), header_offset = rd32(sz - 4);
    if ((version != CDI_V2 && version != CDI_V3 && version != CDI_V35) || header_offset == 0) {
        printf("\nCDI: bad image (version=%08x header_offset=%08x)", version, header_offset);
        return false;
    }

    u64 cur = (version == CDI_V35) ? (sz - header_offset) : header_offset;
    bool oob = false;
    auto need = [&](u64 c, u64 n) { if (c + n > sz) oob = true; return !oob; };
    auto u16at = [&](u64 &c) -> u16 { if (!need(c, 2)) return 0; u16 v = rd16(c); c += 2; return v; };
    auto u32at = [&](u64 &c) -> u32 { if (!need(c, 4)) return 0; u32 v = rd32(c); c += 4; return v; };
    static const u8 MARK[10] = {0, 0, 0x01, 0, 0, 0, 0xFF, 0xFF, 0xFF, 0xFF};

    const u16 sessions = u16at(cur);
    if (sessions == 0 || sessions > 255) { printf("\nCDI: bad session count %u", sessions); return false; }

    struct CopyJob { u64 src_off; u32 fad; u32 nsec; u32 ssize; };
    std::vector<CopyJob> jobs;
    u64 data_pos = 0;
    i32 gtrk = 0;
    u32 max_fad = 150;

    for (u32 s = 0; s < sessions && !oob; s++) {
        u16 ntracks = u16at(cur);
        for (u32 ti = 0; ti < ntracks && !oob; ti++) {
            gtrk++;
            u32 t = u32at(cur); if (t != 0) cur += 8;
            if (!need(cur, 20) || memcmp(buf + cur, MARK, 10) || memcmp(buf + cur + 10, MARK, 10)) {
                printf("\nCDI: track %d start mark not found", gtrk); return false;
            }
            cur += 20;
            cur += 4;
            u8 fnl = need(cur, 1) ? buf[cur] : 0; cur += 1;
            cur += fnl;
            cur += 11 + 4 + 4;
            t = u32at(cur); if (t == 0x80000000) cur += 8;
            cur += 2;
            u32 pregap = u32at(cur);
            u32 length = u32at(cur);
            cur += 6;
            u32 mode = u32at(cur);
            cur += 12;
            u32 start_lba = u32at(cur);
            u32 total_length = u32at(cur);
            cur += 16;
            u32 ssv = u32at(cur);
            cur += 29;
            if (version != CDI_V2) { cur += 5; t = u32at(cur); if (t == 0xffffffff) cur += 78; }
            if (oob) break;

            u32 ssize;
            switch (ssv) { case 0: ssize = 2048; break; case 1: ssize = 2336; break;
                           case 2: ssize = 2352; break; case 4: ssize = 2448; break;
                           default: printf("\nCDI: track %d bad sector size value %u", gtrk, ssv); return false; }
            if (mode > 2) { printf("\nCDI: track %d unsupported mode %u", gtrk, mode); return false; }

            u32 fad = start_lba + pregap;
            tracks.push_back({});
            CDROM_cue_track &tr = tracks.back();
            tr.track_no = gtrk;
            tr.session = static_cast<i32>(s) + 1;
            tr.file_index = ci;
            tr.sector_size = ssize;
            tr.mode = (mode == 0) ? CDMODE_AUDIO : (mode == 1) ? CDMODE_MODE1 : CDMODE_MODE2;
            tr.area = (start_lba >= 45000) ? GD_AREA_HIGH : GD_AREA_LOW;
            tr.idx0_lba = tr.idx1_lba = fad;
            tr.pregap_lba = pregap;
            tr.file_lba = 0;
            tr.num_sectors = length;

            jobs.push_back({data_pos + static_cast<u64>(pregap) * ssize, fad, length, ssize});
            if (fad + length > max_fad) max_fad = fad + length;
            data_pos += static_cast<u64>(total_length) * ssize;
        }
        cur += 4 + 8;
        if (version != CDI_V2) cur += 1;
    }
    if (oob) { printf("\nCDI: descriptor ran past EOF (truncated/unsupported)"); return false; }
    if (tracks.empty()) return false;

    num_tracks = static_cast<u32>(tracks.size());
    end_of_last_track = max_fad - 1;

    u64 total_size = static_cast<u64>(max_fad + 2) * 2352;
    data.allocate(total_size);
    data.clear();

    for (auto &j : jobs) {
        u8 *dst = data.ptr + static_cast<u64>(j.fad) * 2352;
        const u8 *src = buf + j.src_off;
        for (u32 i = 0; i < j.nsec; i++) {
            if (j.src_off + static_cast<u64>(i + 1) * j.ssize > sz) break;
            if (j.ssize >= 2352) memcpy(dst, src, 2352); // 2352 raw, or 2448
            else { memset(dst, 0, 2352); memcpy(dst + 16, src, j.ssize); } // 2048 mode1 / 2336 mode2: after sync+header
            src += j.ssize;
            dst += 2352;
        }
    }

    compute_disc_meta();
    {
        bool m1 = false, m2 = false, da = false;
        for (const auto &t : tracks)
            switch (t.mode) { case CDMODE_MODE1: m1 = true; break; case CDMODE_MODE2: m2 = true; break; default: da = true; break; }
        disc_format = m2 ? 2 : (m1 && da) ? 3 : m1                          ? 1 : 0; // CD-ROM XA / CD-Extra / CD-ROM / CD-DA
    }
    build_gdrom_toc(gdrom_toc[0], GD_AREA_LOW, mfs);
    build_gdrom_toc(gdrom_toc[1], GD_AREA_HIGH, mfs);
    valid = true;
    printf("\nCDI: parsed %u session(s), %u track(s); disc end FAD %u; disc_format %u", sessions, num_tracks, end_of_last_track, disc_format);
    return true;
}

void CDROM_DISC::global_CD_time(u32 LBA, u32 &mm, u32 &ss, u32 &ff)
{
    ff = LBA % 75;
    ss = (LBA / 75) % 60;
    mm = LBA / (75 * 60);

}

u32 CDROM_DISC::get_track_from_LBA(u32 LBA) {
    u32 cur_track = 0;
    for (u32 i = 0; i < num_tracks; i++) {
        auto &t = tracks[i];
        if (t.idx0_lba > LBA) break;
        cur_track = i;
    }
    return cur_track;
}

void CDROM_DISC::track_CD_time(u32 LBA, u32 &track_num, u32 &index, u32 &mm, u32 &ss, u32 &ff)
{
    track_num = get_track_from_LBA(LBA);
    i32 track_LBA = tracks[track_num].idx0_lba;
    i32 rel_LBA = (LBA - track_LBA);
    if (rel_LBA < 0) {
        printf("\nERROR RELATIVE LBA <0");
        return;
    }
    ff = rel_LBA % 75;
    ss = (rel_LBA / 75) % 60;
    mm = (rel_LBA / (75 * 60));
    index = LBA < tracks[track_num].idx1_lba ? 0 : 1;
}
