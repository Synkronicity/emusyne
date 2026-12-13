#include "audio_cd_folder.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <vector>

#define DR_FLAC_NO_STDIO
#include "dr_libs/dr_flac.h"

namespace audio_cd {
namespace {

namespace fs = std::filesystem;

constexpr u32 frames_per_sector = 588; // 2352 bytes of 16-bit stereo
constexpr u32 cd_rate = 44100;
constexpr u32 max_sectors = 99 * 60 * 75 - 150; // 99 minutes, less the lead-in

fs::path utf8_path(const std::string &path) { return fs::path(std::u8string(path.begin(), path.end())); }

std::FILE *open_file(const std::string &path) {
#if defined(_WIN32)
    return _wfopen(utf8_path(path).c_str(), L"rb");
#else
    return std::fopen(path.c_str(), "rb");
#endif
}

std::string lower(std::string s) {
    for (char &c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

bool ends_with(const std::string &s, const char *suffix) {
    const size_t n = std::strlen(suffix);
    return s.size() >= n && s.compare(s.size() - n, n, suffix) == 0;
}

// Names in the order a person numbers them: "2 Song" before "10 Song".
bool natural_less(const std::string &a, const std::string &b) {
    size_t i = 0, j = 0;
    while (i < a.size() && j < b.size()) {
        if (std::isdigit(static_cast<unsigned char>(a[i])) && std::isdigit(static_cast<unsigned char>(b[j]))) {
            size_t ie = i, je = j;
            while (ie < a.size() && std::isdigit(static_cast<unsigned char>(a[ie]))) ++ie;
            while (je < b.size() && std::isdigit(static_cast<unsigned char>(b[je]))) ++je;
            const std::string na = a.substr(i, ie - i), nb = b.substr(j, je - j);
            const size_t za = na.find_first_not_of('0'), zb = nb.find_first_not_of('0');
            const std::string ta = za == std::string::npos ? "" : na.substr(za), tb = zb == std::string::npos ? "" : nb.substr(zb);
            if (ta.size() != tb.size()) return ta.size() < tb.size();
            if (ta != tb) return ta < tb;
            i = ie, j = je;
            continue;
        }
        const int ca = std::tolower(static_cast<unsigned char>(a[i])), cb = std::tolower(static_cast<unsigned char>(b[j]));
        if (ca != cb) return ca < cb;
        ++i, ++j;
    }
    return a.size() - i < b.size() - j;
}

u32 le32(const u8 *p) { return u32(p[0]) | u32(p[1]) << 8 | u32(p[2]) << 16 | u32(p[3]) << 24; }
u16 le16(const u8 *p) { return static_cast<u16>(p[0] | p[1] << 8); }

struct wav_song final : song_decoder {
    std::FILE *f{};
    u64 data_at{}, count{}, position{};
    u16 channels{}, bits{}, block{};
    bool is_float{};
    ~wav_song() override {
        if (f) std::fclose(f);
    }
    u64 frames() const override { return count; }
    bool seek(u64 frame) override {
        if (frame > count) return false;
        position = frame;
#if defined(_WIN32)
        return !_fseeki64(f, static_cast<i64>(data_at + frame * block), SEEK_SET);
#else
        return !fseeko(f, static_cast<off_t>(data_at + frame * block), SEEK_SET);
#endif
    }
    u64 read(i16 *out, u64 wanted) override {
        wanted = std::min(wanted, count - position);
        std::vector<u8> raw(static_cast<size_t>(wanted) * block);
        const u64 got = std::fread(raw.data(), block, static_cast<size_t>(wanted), f);
        const u32 bytes = bits / 8;
        for (u64 n = 0; n < got; ++n)
            for (u32 c = 0; c < 2; ++c) {
                const u8 *s = raw.data() + n * block + std::min<u32>(c, channels - 1) * bytes;
                i32 v;
                if (is_float) {
                    float x;
                    std::memcpy(&x, s, 4);
                    v = static_cast<i32>(std::clamp(x, -1.0f, 1.0f) * 32767.0f);
                } else if (bits == 8) v = (s[0] - 128) << 8;
                else if (bits == 16) v = static_cast<i16>(le16(s));
                else if (bits == 24) v = static_cast<i32>(u32(s[0]) << 8 | u32(s[1]) << 16 | u32(s[2]) << 24) >> 16;
                else v = static_cast<i32>(le32(s)) >> 16;
                out[n * 2 + c] = static_cast<i16>(v);
            }
        position += got;
        return got;
    }
};

std::unique_ptr<song_decoder> open_wav(const std::string &path, std::string &error) {
    auto song = std::make_unique<wav_song>();
    song->f = open_file(path);
    u8 head[12];
    if (!song->f || std::fread(head, 1, 12, song->f) != 12 || std::memcmp(head, "RIFF", 4) || std::memcmp(head + 8, "WAVE", 4)) {
        error = "it is not a WAV file";
        return nullptr;
    }
    u32 rate = 0, format = 0;
    for (;;) {
        u8 chunk[8];
        if (std::fread(chunk, 1, 8, song->f) != 8) {
            error = "its WAV header has no data";
            return nullptr;
        }
        const u32 size = le32(chunk + 4);
        if (!std::memcmp(chunk, "fmt ", 4)) {
            std::vector<u8> fmt(std::max<u32>(size, 16));
            if (std::fread(fmt.data(), 1, size, song->f) != size) break;
            format = le16(fmt.data());
            song->channels = le16(fmt.data() + 2);
            rate = le32(fmt.data() + 4);
            song->block = le16(fmt.data() + 12);
            song->bits = le16(fmt.data() + 14);
            if (format == 0xfffe && size >= 26) format = le16(fmt.data() + 24); // WAVE_FORMAT_EXTENSIBLE: its subformat
            if (size & 1) std::fgetc(song->f);
        } else if (!std::memcmp(chunk, "data", 4)) {
            song->data_at = static_cast<u64>(std::ftell(song->f));
            if (!song->block) break;
            song->count = size / song->block;
            break;
        } else if (std::fseek(song->f, static_cast<long>(size + (size & 1)), SEEK_CUR)) {
            break;
        }
    }
    song->is_float = format == 3 && song->bits == 32;
    if (!song->block || (format != 1 && !song->is_float) || song->channels < 1 || song->channels > 2 ||
        (song->bits != 8 && song->bits != 16 && song->bits != 24 && song->bits != 32) || song->block != song->channels * song->bits / 8) {
        error = "its WAV format is not PCM of 8 to 32 bits, mono or stereo";
        return nullptr;
    }
    if (rate != cd_rate) {
        error = "it is " + std::to_string(rate) + " Hz, and a CD is 44100 Hz";
        return nullptr;
    }
    if (!song->seek(0)) {
        error = "it cannot be read";
        return nullptr;
    }
    return song;
}

struct flac_song final : song_decoder {
    std::FILE *f{};
    drflac *flac{};
    u64 count{};
    ~flac_song() override {
        if (flac) drflac_close(flac);
        if (f) std::fclose(f);
    }
    static size_t on_read(void *user, void *out, size_t bytes) { return std::fread(out, 1, bytes, static_cast<flac_song *>(user)->f); }
    static drflac_bool32 on_seek(void *user, int offset, drflac_seek_origin origin) {
        return !std::fseek(static_cast<flac_song *>(user)->f, offset, origin == DRFLAC_SEEK_SET ? SEEK_SET : origin == DRFLAC_SEEK_END ? SEEK_END : SEEK_CUR);
    }
    static drflac_bool32 on_tell(void *user, drflac_int64 *cursor) {
        *cursor = std::ftell(static_cast<flac_song *>(user)->f);
        return *cursor >= 0;
    }
    u64 frames() const override { return count; }
    bool seek(u64 frame) override { return drflac_seek_to_pcm_frame(flac, frame); }
    u64 read(i16 *out, u64 wanted) override {
        if (flac->channels == 2) return drflac_read_pcm_frames_s16(flac, wanted, out);
        std::vector<i16> mono(static_cast<size_t>(wanted));
        const u64 got = drflac_read_pcm_frames_s16(flac, wanted, mono.data());
        for (u64 n = 0; n < got; ++n) out[n * 2] = out[n * 2 + 1] = mono[n];
        return got;
    }
};

std::unique_ptr<song_decoder> open_flac(const std::string &path, std::string &error) {
    auto song = std::make_unique<flac_song>();
    song->f = open_file(path);
    if (song->f) song->flac = drflac_open(&flac_song::on_read, &flac_song::on_seek, &flac_song::on_tell, song.get(), nullptr);
    if (!song->flac) {
        error = "it is not a FLAC file";
        return nullptr;
    }
    if (song->flac->channels < 1 || song->flac->channels > 2) {
        error = "it has more than two channels";
        return nullptr;
    }
    if (song->flac->sampleRate != cd_rate) {
        error = "it is " + std::to_string(song->flac->sampleRate) + " Hz, and a CD is 44100 Hz";
        return nullptr;
    }
    song->count = song->flac->totalPCMFrameCount;
    if (!song->count) {
        error = "its length is not in its header";
        return nullptr;
    }
    return song;
}

// The disc: its tracks, and the song a read is in, open.
struct disc {
    struct track {
        std::string path;
        u32 start{}, sectors{};
        u64 frames{};
    };
    std::vector<track> tracks;
    opener open;
    std::mutex lock;
    size_t open_track = ~size_t(0);
    std::unique_ptr<song_decoder> song;
    u64 song_at{};

    // The frames of the CD from frame (of the whole disc) into out: its songs', and silence after each song to its
    // track's end.
    bool read(u64 frame, i16 *out, u64 count) {
        std::lock_guard<std::mutex> hold(lock);
        while (count) {
            size_t t = 0;
            while (t + 1 < tracks.size() && frame >= u64(tracks[t + 1].start) * frames_per_sector) ++t;
            const track &tr = tracks[t];
            const u64 first = u64(tr.start) * frames_per_sector, end = u64(tr.start + tr.sectors) * frames_per_sector;
            if (frame < first || frame >= end) return false;
            const u64 local = frame - first, here = std::min(count, end - frame);
            u64 done = 0;
            if (local < tr.frames) {
                if (open_track != t) {
                    std::string error;
                    song = open(tr.path, error);
                    open_track = song ? t : ~size_t(0);
                    song_at = 0;
                    if (!song) return false;
                }
                if (song_at != local) {
                    if (!song->seek(local)) return false;
                    song_at = local;
                }
                const u64 wanted = std::min(here, tr.frames - local);
                done = song->read(out, wanted);
                song_at += done;
            }
            std::fill(out + done * 2, out + here * 2, i16{0});
            out += here * 2;
            frame += here;
            count -= here;
        }
        return true;
    }
};

bool read_disc(void *context, u64 offset, u8 *out, u64 bytes) {
    if (offset % 4 || bytes % 4) return false;
    std::vector<i16> frames(static_cast<size_t>(bytes / 2));
    if (!static_cast<disc *>(context)->read(offset / 4, frames.data(), bytes / 4)) return false;
    for (size_t n = 0; n < frames.size(); ++n) { // CD-DA: little-endian samples, left then right
        out[n * 2] = static_cast<u8>(frames[n]);
        out[n * 2 + 1] = static_cast<u8>(static_cast<u16>(frames[n]) >> 8);
    }
    return true;
}

} // namespace

std::unique_ptr<song_decoder> open_builtin(const std::string &path, std::string &error) {
    const std::string name = lower(path);
    if (ends_with(name, ".wav")) return open_wav(path, error);
    if (ends_with(name, ".flac")) return open_flac(path, error);
    error = "it is not a WAV or FLAC file";
    return nullptr;
}

bool is_song_name(const std::string &name) {
    const std::string n = lower(name);
    return ends_with(n, ".wav") || ends_with(n, ".flac") || ends_with(n, ".mp3");
}

bool from_folder(const std::string &folder, const opener &open, multi_file_set &mfs, std::string &error, std::string &note) {
    std::vector<std::string> names;
    std::error_code ec;
    for (const fs::directory_entry &entry : fs::directory_iterator(utf8_path(folder), ec)) {
        if (!entry.is_regular_file(ec)) continue;
        const std::u8string name = entry.path().filename().u8string();
        const std::string text(name.begin(), name.end());
        if (is_song_name(text)) names.push_back(text);
    }
    if (ec) {
        error = "the folder cannot be read";
        return false;
    }
    std::sort(names.begin(), names.end(), natural_less);
    auto cd = std::make_shared<disc>();
    cd->open = open;
    u32 at = 0;
    for (const std::string &name : names) {
        const fs::path path = utf8_path(folder) / utf8_path(name);
        const std::u8string p8 = path.u8string();
        const std::string full(p8.begin(), p8.end());
        std::string why;
        const std::unique_ptr<song_decoder> song = open(full, why);
        if (!song || !song->frames()) {
            note += (note.empty() ? "" : "; ") + name + " left out: " + (why.empty() ? "it holds no sound" : why);
            continue;
        }
        if (cd->tracks.size() == 99) {
            note += (note.empty() ? "" : "; ") + std::string("a CD holds 99 tracks: the songs from ") + name + " are left out";
            break;
        }
        const u32 sectors = static_cast<u32>((song->frames() + frames_per_sector - 1) / frames_per_sector);
        if (at + sectors > max_sectors) {
            note += (note.empty() ? "" : "; ") + std::string("a CD holds 99 minutes: the songs from ") + name + " are left out";
            break;
        }
        cd->tracks.push_back({full, at, sectors, song->frames()});
        at += sectors;
    }
    if (cd->tracks.empty()) {
        error = names.empty() ? "the folder has no songs (.wav, .flac or .mp3)" : "no song in the folder could be read: " + note;
        return false;
    }
    mfs.clear();
    const std::u8string leaf = utf8_path(folder).filename().u8string();
    read_file_buf &file = mfs.files.emplace_back(); // the folder, which the reader reads
    std::snprintf(file.name, sizeof file.name, "%s", std::string(leaf.begin(), leaf.end()).c_str());
    std::snprintf(file.path, sizeof file.path, "%s", folder.c_str());
    file.reference_only = true;
    for (size_t n = 0; n < cd->tracks.size(); ++n) {
        cd_track_desc t{};
        t.track_no = static_cast<int>(n + 1);
        t.mode = 0; // audio
        t.idx0_file_lba = t.idx1_file_lba = cd->tracks[n].start;
        t.disc_fad = cd->tracks[n].start + 150;
        t.data_frames = cd->tracks[n].sectors;
        t.stored_sector_size = 2352;
        mfs.disc_toc.push_back(t);
    }
    mfs.disc_rd = {};
    mfs.disc_rd.ctx = cd.get();
    mfs.disc_rd.read_bytes = &read_disc;
    mfs.disc_rd.bytes = u64(at) * 2352;
    mfs.disc_source = cd;
    return true;
}

} // namespace audio_cd
