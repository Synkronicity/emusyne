#pragma once
#include <functional>
#include <span>
#include <string>
#include <vector>

#include "fatx.h"
#include "helpers/int.h"

// The Xbox's custom soundtracks, as the dashboard keeps them on the hard disk's E: (xboxdevwiki, Soundtracks):
// TDATA\FFFE0000\MUSIC\ST.DB, the database, and the songs as WMA files: a song's ID holds its soundtrack's ID in its
// high 16 bits and its place in the low, and its file is the high half in four hex digits, a folder, and the whole
// ID in eight (soundtrack 1's third song: MUSIC\0001\00010002.wma), as the dashboard finds them (the wiki's
// "decimal" is not what the dashboard plays: checked on the 4034 dashboard).
//
// ST.DB, little-endian, in 512-byte blocks:
//   0000  the header: 1, the soundtracks' count, the next soundtrack ID, 100 soundtrack IDs, the next song ID
//   0200  a soundtrack a block (up to 100): 21371h, its ID, its songs' count, 84 song group IDs, its length in
//         milliseconds, its name (UTF-16)
//   CA00  a song group a block: 31073h, its soundtrack's ID, its ID, 0, six song IDs, their lengths in
//         milliseconds, their names (six of 32 UTF-16 characters)
// Up to 100 soundtracks of up to 500 songs; names here are cut to 31 characters, which every reading of the
// soundtrack block's name field holds.
namespace xbox_soundtracks {

inline constexpr const char *music_folder = "TDATA/FFFE0000/MUSIC";
inline constexpr u32 max_soundtracks = 100, max_songs = 500, groups_per_soundtrack = 84, songs_per_group = 6;
inline constexpr u32 name_characters = 31;

struct song {
    u32 id{};
    u32 group{};
    std::string name; // UTF-8
    u32 milliseconds{};
};
struct soundtrack {
    u32 id{};
    std::string name; // UTF-8
    u32 milliseconds{};
    std::vector<song> songs; // in their order
};
struct database {
    u32 next_soundtrack_id{};
    u32 next_song_id{};
    std::vector<soundtrack> soundtracks; // in the header's order
};

// ST.DB read; false with why.
bool parse(std::span<const u8> bytes, database &out, std::string &error);
// ST.DB written from db: song groups numbered as they come, soundtrack by soundtrack.
[[nodiscard]] std::vector<u8> build(database &db);
// A song's file below MUSIC: <group>\<song>.wma.
[[nodiscard]] std::string song_file(const song &s);

// A WMA file's header (ASF): its codec, channels, rate, length and title.
struct wma_info {
    bool ok{};
    std::string error;
    u16 format_tag{}; // 160h WMA 1, 161h WMA 2, 162h WMA Pro, 163h WMA Lossless, 0Ah WMA Voice
    u16 channels{};
    u32 sample_rate{}, bytes_per_second{};
    u32 milliseconds{};
    std::string title, author; // UTF-8, from its content description
};
[[nodiscard]] wma_info read_wma(std::span<const u8> file);
// Why the Xbox's games cannot play it (its decoder plays WMA 1 and 2, mono or stereo, up to 48 kHz), or empty.
[[nodiscard]] std::string unplayable(const wma_info &info);

// The disk's soundtracks: ST.DB read (none when there is none yet).
bool read(fatx::volume &e, database &out, std::string &error);
// A soundtrack made of the files (name for the list, the WMA's bytes), written with its songs and ST.DB; its ID.
struct new_song {
    std::string name;
    std::vector<u8> bytes;
};
bool add(fatx::volume &e, const std::string &name, const std::vector<new_song> &songs, const fatx::times &stamps,
         u32 &id, std::string &error);
// A soundtrack and its songs' files removed.
bool remove(fatx::volume &e, u32 soundtrack_id, std::string &error);
// A soundtrack's songs, each read and handed on with a file name to keep ("01 Name.wma").
using song_sink = std::function<bool(const std::string &file_name, std::span<const u8> bytes)>;
bool export_songs(fatx::volume &e, u32 soundtrack_id, const song_sink &sink, std::string &error);

} // namespace xbox_soundtracks
