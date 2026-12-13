#include "xbox_soundtracks.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace xbox_soundtracks {
namespace {

constexpr u32 block = 0x200, header_magic = 1, soundtrack_magic = 0x00021371, group_magic = 0x00031073;
constexpr u32 groups_at = 0xca00; // after the header and 100 soundtrack blocks

u32 le32(std::span<const u8> b, u64 at) {
    return u32(b[at]) | u32(b[at + 1]) << 8 | u32(b[at + 2]) << 16 | u32(b[at + 3]) << 24;
}
u16 le16(std::span<const u8> b, u64 at) { return static_cast<u16>(b[at] | b[at + 1] << 8); }
u64 le64(std::span<const u8> b, u64 at) { return u64(le32(b, at)) | u64(le32(b, at + 4)) << 32; }
void put32(std::vector<u8> &b, u64 at, u32 v) {
    for (int n = 0; n < 4; ++n) b[at + n] = static_cast<u8>(v >> (8 * n));
}

// UTF-16LE (up to a NUL or max units) to UTF-8, and back cut to max units.
std::string from_utf16(std::span<const u8> b, u64 at, u32 units) {
    std::string out;
    for (u32 n = 0; n < units && at + n * 2 + 1 < b.size(); ++n) {
        u32 c = le16(b, at + n * 2);
        if (!c) break;
        if (c >= 0xd800 && c < 0xdc00 && n + 1 < units) {
            const u32 low = le16(b, at + (n + 1) * 2);
            if (low >= 0xdc00 && low < 0xe000) {
                c = 0x10000 + ((c - 0xd800) << 10) + (low - 0xdc00);
                ++n;
            }
        }
        if (c < 0x80) out += static_cast<char>(c);
        else if (c < 0x800) out += {static_cast<char>(0xc0 | c >> 6), static_cast<char>(0x80 | (c & 0x3f))};
        else if (c < 0x10000)
            out += {static_cast<char>(0xe0 | c >> 12), static_cast<char>(0x80 | ((c >> 6) & 0x3f)), static_cast<char>(0x80 | (c & 0x3f))};
        else
            out += {static_cast<char>(0xf0 | c >> 18), static_cast<char>(0x80 | ((c >> 12) & 0x3f)),
                    static_cast<char>(0x80 | ((c >> 6) & 0x3f)), static_cast<char>(0x80 | (c & 0x3f))};
    }
    return out;
}

std::vector<u16> to_utf16(const std::string &s, u32 max_units) {
    std::vector<u16> out;
    for (size_t i = 0; i < s.size();) {
        const u8 c = static_cast<u8>(s[i]);
        u32 cp = c, extra = 0;
        if (c >= 0xf0) cp = c & 7, extra = 3;
        else if (c >= 0xe0) cp = c & 15, extra = 2;
        else if (c >= 0xc0) cp = c & 31, extra = 1;
        ++i;
        for (u32 k = 0; k < extra && i < s.size(); ++k, ++i) cp = cp << 6 | (static_cast<u8>(s[i]) & 0x3f);
        if (cp >= 0x10000) {
            if (out.size() + 2 > max_units) break;
            cp -= 0x10000;
            out.push_back(static_cast<u16>(0xd800 + (cp >> 10)));
            out.push_back(static_cast<u16>(0xdc00 + (cp & 0x3ff)));
        } else {
            if (out.size() + 1 > max_units) break;
            out.push_back(static_cast<u16>(cp));
        }
    }
    return out;
}

void put_name(std::vector<u8> &b, u64 at, const std::string &name) {
    const std::vector<u16> units = to_utf16(name, name_characters);
    for (size_t n = 0; n < units.size(); ++n) {
        b[at + n * 2] = static_cast<u8>(units[n]);
        b[at + n * 2 + 1] = static_cast<u8>(units[n] >> 8);
    }
}

bool same_guid(std::span<const u8> b, u64 at, const u8 (&guid)[16]) { return at + 16 <= b.size() && !std::memcmp(b.data() + at, guid, 16); }

// ASF GUIDs as stored (the first three fields little-endian).
constexpr u8 asf_header[16] = {0x30, 0x26, 0xb2, 0x75, 0x8e, 0x66, 0xcf, 0x11, 0xa6, 0xd9, 0x00, 0xaa, 0x00, 0x62, 0xce, 0x6c};
constexpr u8 asf_file_properties[16] = {0xa1, 0xdc, 0xab, 0x8c, 0x47, 0xa9, 0xcf, 0x11, 0x8e, 0xe4, 0x00, 0xc0, 0x0c, 0x20, 0x53, 0x65};
constexpr u8 asf_stream_properties[16] = {0x91, 0x07, 0xdc, 0xb7, 0xb7, 0xa9, 0xcf, 0x11, 0x8e, 0xe6, 0x00, 0xc0, 0x0c, 0x20, 0x53, 0x65};
constexpr u8 asf_audio_media[16] = {0x40, 0x9e, 0x69, 0xf8, 0x4d, 0x5b, 0xcf, 0x11, 0xa8, 0xfd, 0x00, 0x80, 0x5f, 0x5c, 0x44, 0x2b};
constexpr u8 asf_content_description[16] = {0x33, 0x26, 0xb2, 0x75, 0x8e, 0x66, 0xcf, 0x11, 0xa6, 0xd9, 0x00, 0xaa, 0x00, 0x62, 0xce, 0x6c};

} // namespace

bool parse(std::span<const u8> b, database &out, std::string &error) {
    out = {};
    if (b.size() < groups_at || le32(b, 0) != header_magic) {
        error = "ST.DB is not a soundtrack database (its header is wrong).";
        return false;
    }
    const u32 count = le32(b, 4);
    if (count > max_soundtracks) {
        error = "ST.DB says it holds more than 100 soundtracks.";
        return false;
    }
    out.next_soundtrack_id = le32(b, 8);
    out.next_song_id = le32(b, 0x19c);
    // The song groups by ID, from their blocks: each group's block sits at its ID, so a group naming another ID is
    // damage (and writing the file back would make room for every group up to it).
    struct group_info {
        u32 soundtrack, ids[6], ms[6];
        std::string names[6];
    };
    std::vector<std::pair<u32, group_info>> groups;
    for (u64 at = groups_at; at + block <= b.size(); at += block) {
        if (le32(b, at) != group_magic) continue;
        if (le32(b, at + 8) != (at - groups_at) / block) {
            error = "ST.DB is damaged: a song group's block does not carry its own number.";
            return false;
        }
        group_info g{};
        g.soundtrack = le32(b, at + 4);
        for (int n = 0; n < 6; ++n) {
            g.ids[n] = le32(b, at + 0x10 + n * 4);
            g.ms[n] = le32(b, at + 0x28 + n * 4);
            g.names[n] = from_utf16(b, at + 0x40 + n * 64, 32);
        }
        groups.emplace_back(le32(b, at + 8), std::move(g));
    }
    // The soundtracks, in the header's order of IDs, each from the block that carries its ID.
    for (u32 i = 0; i < count; ++i) {
        const u32 id = le32(b, 0x0c + i * 4);
        soundtrack st;
        bool found = false;
        for (u32 slot = 0; slot < max_soundtracks && !found; ++slot) {
            const u64 at = block + u64(slot) * block;
            if (le32(b, at) != soundtrack_magic || le32(b, at + 4) != id) continue;
            found = true;
            st.id = id;
            const u32 songs = le32(b, at + 8);
            st.milliseconds = le32(b, at + 0x15c);
            st.name = from_utf16(b, at + 0x160, 64);
            if (songs > max_songs) {
                error = "ST.DB's soundtrack " + st.name + " says it holds more than 500 songs.";
                return false;
            }
            for (u32 g = 0; g < groups_per_soundtrack && st.songs.size() < songs; ++g) {
                const u32 group_id = le32(b, at + 0x0c + g * 4);
                const auto it = std::find_if(groups.begin(), groups.end(), [&](const auto &e) { return e.first == group_id; });
                if (it == groups.end()) {
                    error = "ST.DB's soundtrack " + st.name + " names a song group it does not hold.";
                    return false;
                }
                for (int n = 0; n < 6 && st.songs.size() < songs; ++n)
                    st.songs.push_back({it->second.ids[n], group_id, it->second.names[n], it->second.ms[n]});
            }
        }
        if (!found) {
            error = "ST.DB names a soundtrack it does not hold.";
            return false;
        }
        out.soundtracks.push_back(std::move(st));
    }
    return true;
}

std::vector<u8> build(database &db) {
    // Song groups keep their IDs; songs without one (group ~0u) get the lowest free, six to a group.
    std::vector<bool> used;
    const auto mark = [&](u32 g) {
        if (g >= used.size()) used.resize(g + 1);
        used[g] = true;
    };
    for (const soundtrack &st : db.soundtracks)
        for (const song &sg : st.songs)
            if (sg.group != ~0u) mark(sg.group);
    u32 free_from = 0;
    const auto take = [&] {
        while (free_from < used.size() && used[free_from]) ++free_from;
        mark(free_from);
        return free_from;
    };
    for (soundtrack &st : db.soundtracks)
        for (size_t s = 0; s < st.songs.size(); s += 6)
            if (st.songs[s].group == ~0u) {
                const u32 g = take();
                for (size_t n = s; n < s + 6 && n < st.songs.size(); ++n) st.songs[n].group = g;
            }
    std::vector<u8> b(groups_at + u64(used.size()) * block);
    put32(b, 0, header_magic);
    put32(b, 4, static_cast<u32>(db.soundtracks.size()));
    u32 max_song = 0, max_st = 0;
    for (size_t i = 0; i < db.soundtracks.size(); ++i) {
        soundtrack &st = db.soundtracks[i];
        put32(b, 0x0c + i * 4, st.id);
        // A soundtrack's block at its ID (IDs are kept under 100 and reused).
        const u64 at = block + u64(st.id % max_soundtracks) * block;
        put32(b, at, soundtrack_magic);
        put32(b, at + 4, st.id);
        put32(b, at + 8, static_cast<u32>(st.songs.size()));
        u32 total = 0, slot = 0;
        for (size_t s = 0; s < st.songs.size();) {
            const u32 group = st.songs[s].group;
            put32(b, at + 0x0c + u64(slot++) * 4, group);
            const u64 g = groups_at + u64(group) * block;
            put32(b, g, group_magic);
            put32(b, g + 4, st.id);
            put32(b, g + 8, group);
            for (u32 n = 0; n < 6 && s < st.songs.size() && st.songs[s].group == group; ++n, ++s) {
                const song &sg = st.songs[s];
                put32(b, g + 0x10 + n * 4, sg.id);
                put32(b, g + 0x28 + n * 4, sg.milliseconds);
                put_name(b, g + 0x40 + n * 64, sg.name);
                total += sg.milliseconds;
                max_song = std::max(max_song, sg.id + 1);
            }
        }
        st.milliseconds = total;
        put32(b, at + 0x15c, total);
        put_name(b, at + 0x160, st.name);
        max_st = std::max(max_st, st.id + 1);
    }
    db.next_soundtrack_id = std::max(db.next_soundtrack_id, max_st);
    db.next_song_id = std::max(db.next_song_id, max_song);
    put32(b, 8, db.next_soundtrack_id);
    put32(b, 0x19c, db.next_song_id);
    return b;
}

std::string song_file(const song &s) {
    char text[24];
    std::snprintf(text, sizeof text, "%04x/%08x.wma", s.id >> 16, s.id);
    return text;
}

wma_info read_wma(std::span<const u8> f) {
    wma_info info;
    if (!same_guid(f, 0, asf_header) || f.size() < 30) {
        info.error = "This is not a WMA file (it has no ASF header).";
        return info;
    }
    const u64 header_end = std::min<u64>(le64(f, 16), f.size());
    u64 preroll = 0, duration = 0;
    bool audio = false;
    for (u64 at = 30; at + 24 <= header_end;) {
        const u64 size = le64(f, at + 16);
        if (size < 24 || at + size > header_end) break;
        const u64 d = at + 24;
        if (same_guid(f, at, asf_file_properties) && size >= 24 + 80) {
            duration = le64(f, d + 40);
            preroll = le64(f, d + 56);
        } else if (same_guid(f, at, asf_stream_properties) && size >= 24 + 54 + 16 && same_guid(f, d, asf_audio_media) && !audio) {
            const u64 w = d + 54;
            info.format_tag = le16(f, w);
            info.channels = le16(f, w + 2);
            info.sample_rate = le32(f, w + 4);
            info.bytes_per_second = le32(f, w + 8);
            audio = true;
        } else if (same_guid(f, at, asf_content_description) && size >= 24 + 10) {
            const u16 title = le16(f, d), author = le16(f, d + 2);
            if (d + 10 + title + author <= at + size) {
                info.title = from_utf16(f, d + 10, title / 2);
                info.author = from_utf16(f, d + 10 + title, author / 2);
            }
        }
        at += size;
    }
    if (!audio) {
        info.error = "The WMA file has no audio stream.";
        return info;
    }
    const u64 ms = duration / 10000;
    info.milliseconds = static_cast<u32>(ms > preroll ? ms - preroll : ms);
    info.ok = true;
    return info;
}

std::string unplayable(const wma_info &info) {
    if (!info.ok) return info.error;
    switch (info.format_tag) {
    case 0x160: case 0x161: break;
    case 0x162: return "It is WMA Pro, which the Xbox's games cannot play (only WMA 1 and 2).";
    case 0x163: return "It is WMA Lossless, which the Xbox's games cannot play (only WMA 1 and 2).";
    case 0x00a: return "It is WMA Voice, which the Xbox's games cannot play (only WMA 1 and 2).";
    default: return "Its codec is not WMA 1 or 2, which the Xbox's games play.";
    }
    if (info.channels < 1 || info.channels > 2) return "It has more than two channels; the Xbox's games play mono and stereo.";
    if (info.sample_rate > 48000 || info.sample_rate < 8000) return "Its sample rate is outside the 8 to 48 kHz the Xbox's games play.";
    return {};
}

bool read(fatx::volume &e, database &out, std::string &error) {
    out = {};
    std::vector<u8> bytes;
    fatx::entry stat;
    if (!e.stat(std::string(music_folder) + "/ST.DB", stat)) return true; // no soundtracks yet
    if (!e.read(std::string(music_folder) + "/ST.DB", bytes)) {
        error = "ST.DB cannot be read.";
        return false;
    }
    return parse(bytes, out, error);
}

bool add(fatx::volume &e, const std::string &name, const std::vector<new_song> &songs, const fatx::times &stamps, u32 &id,
         std::string &error) {
    database db;
    if (!read(e, db, error)) return false;
    if (db.soundtracks.size() >= max_soundtracks) {
        error = "The Xbox holds 100 soundtracks at most.";
        return false;
    }
    if (songs.empty() || songs.size() > max_songs) {
        error = songs.empty() ? "A soundtrack needs at least one song." : "A soundtrack holds 500 songs at most.";
        return false;
    }
    soundtrack st;
    st.id = 0; // the lowest ID free, under 100
    while (std::any_of(db.soundtracks.begin(), db.soundtracks.end(), [&](const soundtrack &o) { return o.id == st.id; })) ++st.id;
    st.name = name;
    // A song's ID: its soundtrack's in the high 16 bits, its place in the low (the dashboard finds its file there).
    u32 next_song = st.id << 16;
    for (const new_song &ns : songs) {
        const wma_info info = read_wma(ns.bytes);
        if (const std::string why = unplayable(info); !why.empty()) {
            error = ns.name + ": " + why;
            return false;
        }
        st.songs.push_back({next_song++, ~0u, ns.name, info.milliseconds});
    }
    db.soundtracks.push_back(st);
    const std::vector<u8> bytes = build(db); // gives the new songs their groups
    if (bytes.size() > groups_at + 9999u * block) {
        error = "The soundtrack database is full.";
        return false;
    }
    // The songs first, ST.DB last: an ST.DB on the disk only ever names files that are there.
    const std::string music = music_folder;
    const soundtrack &added = db.soundtracks.back();
    for (size_t n = 0; n < added.songs.size(); ++n) {
        const std::string file = song_file(added.songs[n]);
        if (!e.make_directories(music + "/" + file.substr(0, 4), stamps) || !e.write_file(music + "/" + file, songs[n].bytes, stamps)) {
            error = "The disk has no room for " + songs[n].name + ".";
            return false;
        }
    }
    if (!e.write_file(music + "/ST.DB", bytes, stamps) || !e.flush()) {
        error = "ST.DB cannot be written.";
        return false;
    }
    id = added.id;
    return true;
}

bool remove(fatx::volume &e, u32 soundtrack_id, std::string &error) {
    database db;
    if (!read(e, db, error)) return false;
    const auto it = std::find_if(db.soundtracks.begin(), db.soundtracks.end(), [&](const soundtrack &s) { return s.id == soundtrack_id; });
    if (it == db.soundtracks.end()) {
        error = "The disk has no such soundtrack.";
        return false;
    }
    const std::string music = music_folder;
    const std::vector<song> gone = it->songs;
    db.soundtracks.erase(it);
    const std::vector<u8> bytes = build(db);
    // ST.DB without it first, then its files and its groups' folders.
    fatx::times stamps{};
    fatx::entry existing;
    if (e.stat(music + "/ST.DB", existing)) stamps = existing.stamps;
    if (!e.write_file(music + "/ST.DB", bytes, stamps)) {
        error = "ST.DB cannot be written.";
        return false;
    }
    for (const song &sg : gone) (void)e.remove(music + "/" + song_file(sg));
    for (const song &sg : gone) {
        std::vector<fatx::entry> left;
        const std::string folder = music + "/" + song_file(sg).substr(0, 4);
        if (e.list(folder, left) && left.empty()) (void)e.remove(folder);
    }
    return e.flush();
}

bool export_songs(fatx::volume &e, u32 soundtrack_id, const song_sink &sink, std::string &error) {
    database db;
    if (!read(e, db, error)) return false;
    for (const soundtrack &st : db.soundtracks) {
        if (st.id != soundtrack_id) continue;
        for (size_t n = 0; n < st.songs.size(); ++n) {
            std::vector<u8> bytes;
            if (!e.read(std::string(music_folder) + "/" + song_file(st.songs[n]), bytes)) {
                error = "The song " + st.songs[n].name + " cannot be read from the disk.";
                return false;
            }
            std::string name = st.songs[n].name.empty() ? "Song" : st.songs[n].name;
            for (char &c : name)
                if (std::strchr("<>:\"/\\|?*", c) || static_cast<u8>(c) < 0x20) c = '_';
            char number[8];
            std::snprintf(number, sizeof number, "%02zu ", n + 1);
            if (!sink(number + name + ".wma", bytes)) {
                error = "The song " + st.songs[n].name + " cannot be written.";
                return false;
            }
        }
        return true;
    }
    error = "The disk has no such soundtrack.";
    return false;
}

} // namespace xbox_soundtracks
