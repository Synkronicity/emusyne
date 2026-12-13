#include <cstring>

#include "helpers/fatx/xbox_soundtracks.h"
#include "support.h"

// Soundtracks (helpers/fatx/xbox_soundtracks): ST.DB written and read back, WMA headers read and refused, and
// soundtracks added, listed, exported and removed on a volume in memory. The WMA files are made by the test: an
// ASF header with a file properties, an audio stream and a content description object, and no audio data.
namespace fatx_test {

namespace {

void put16(std::vector<u8> &b, u16 v) { b.insert(b.end(), {static_cast<u8>(v), static_cast<u8>(v >> 8)}); }
void put32(std::vector<u8> &b, u32 v) {
    for (int n = 0; n < 4; ++n) b.push_back(static_cast<u8>(v >> (8 * n)));
}
void put64(std::vector<u8> &b, u64 v) {
    for (int n = 0; n < 8; ++n) b.push_back(static_cast<u8>(v >> (8 * n)));
}
void guid(std::vector<u8> &b, std::initializer_list<u8> g) { b.insert(b.end(), g); }
void utf16(std::vector<u8> &b, const char *s) {
    for (; *s; ++s) put16(b, static_cast<u8>(*s));
    put16(b, 0);
}

// A WMA file's header: format tag, channels, rate, length in ms (and 3000 ms of preroll), title.
std::vector<u8> make_wma(u16 tag, u16 channels, u32 rate, u32 ms, const char *title) {
    std::vector<u8> objects;
    { // file properties
        std::vector<u8> o;
        guid(o, {0xa1, 0xdc, 0xab, 0x8c, 0x47, 0xa9, 0xcf, 0x11, 0x8e, 0xe4, 0x00, 0xc0, 0x0c, 0x20, 0x53, 0x65});
        put64(o, 24 + 80);
        o.insert(o.end(), 16, 0); // file ID
        put64(o, 1000); // file size
        put64(o, 0); // created
        put64(o, 1); // data packets
        put64(o, u64(ms + 3000) * 10000); // play duration, 100 ns
        put64(o, u64(ms) * 10000); // send duration
        put64(o, 3000); // preroll, ms
        put32(o, 2);
        put32(o, 1000);
        put32(o, 1000);
        put32(o, 128000);
        objects.insert(objects.end(), o.begin(), o.end());
    }
    { // stream properties: audio
        std::vector<u8> o;
        guid(o, {0x91, 0x07, 0xdc, 0xb7, 0xb7, 0xa9, 0xcf, 0x11, 0x8e, 0xe6, 0x00, 0xc0, 0x0c, 0x20, 0x53, 0x65});
        put64(o, 24 + 54 + 28);
        guid(o, {0x40, 0x9e, 0x69, 0xf8, 0x4d, 0x5b, 0xcf, 0x11, 0xa8, 0xfd, 0x00, 0x80, 0x5f, 0x5c, 0x44, 0x2b});
        o.insert(o.end(), 16, 0); // error correction type
        put64(o, 0);
        put32(o, 28);
        put32(o, 0);
        put16(o, 1);
        put32(o, 0);
        put16(o, tag);
        put16(o, channels);
        put32(o, rate);
        put32(o, 16000);
        put16(o, 2973);
        put16(o, 16);
        put16(o, 10);
        o.insert(o.end(), 10, 0);
        objects.insert(objects.end(), o.begin(), o.end());
    }
    { // content description
        std::vector<u8> text;
        utf16(text, title);
        const u16 title_bytes = static_cast<u16>(text.size());
        utf16(text, "The Test");
        std::vector<u8> o;
        guid(o, {0x33, 0x26, 0xb2, 0x75, 0x8e, 0x66, 0xcf, 0x11, 0xa6, 0xd9, 0x00, 0xaa, 0x00, 0x62, 0xce, 0x6c});
        put64(o, 24 + 10 + text.size());
        put16(o, title_bytes);
        put16(o, static_cast<u16>(text.size() - title_bytes));
        put16(o, 0);
        put16(o, 0);
        put16(o, 0);
        o.insert(o.end(), text.begin(), text.end());
        objects.insert(objects.end(), o.begin(), o.end());
    }
    std::vector<u8> f;
    guid(f, {0x30, 0x26, 0xb2, 0x75, 0x8e, 0x66, 0xcf, 0x11, 0xa6, 0xd9, 0x00, 0xaa, 0x00, 0x62, 0xce, 0x6c});
    put64(f, 30 + objects.size());
    put32(f, 3);
    f.push_back(1);
    f.push_back(2);
    f.insert(f.end(), objects.begin(), objects.end());
    f.insert(f.end(), 64, 0x5a); // stands in for the data object
    return f;
}

void wma() {
    const auto w = xbox_soundtracks::read_wma(make_wma(0x161, 2, 44100, 185000, "Track One"));
    check(w.ok && w.format_tag == 0x161 && w.channels == 2 && w.sample_rate == 44100 && w.milliseconds == 185000 &&
              w.title == "Track One" && w.author == "The Test",
          "a WMA 2 header reads: " + w.error);
    check(xbox_soundtracks::unplayable(w).empty(), "WMA 2 stereo 44.1 kHz plays");
    check(!xbox_soundtracks::unplayable(xbox_soundtracks::read_wma(make_wma(0x162, 2, 44100, 1000, "Pro"))).empty(), "WMA Pro is refused");
    check(!xbox_soundtracks::unplayable(xbox_soundtracks::read_wma(make_wma(0x163, 2, 44100, 1000, "Lossless"))).empty(), "WMA Lossless is refused");
    check(!xbox_soundtracks::unplayable(xbox_soundtracks::read_wma(make_wma(0x161, 6, 48000, 1000, "5.1"))).empty(), "six channels are refused");
    check(!xbox_soundtracks::unplayable(xbox_soundtracks::read_wma(make_wma(0x161, 2, 96000, 1000, "96k"))).empty(), "96 kHz is refused");
    check(!xbox_soundtracks::read_wma(std::vector<u8>{'I', 'D', '3', 3, 0, 0, 0}).ok, "an MP3 is not a WMA");
}

void database_round_trip() {
    xbox_soundtracks::database db;
    for (u32 t = 0; t < 3; ++t) {
        xbox_soundtracks::soundtrack st;
        st.id = t;
        st.name = "Soundtrack " + std::to_string(t) + (t == 1 ? " \xc3\xa9t\xc3\xa9" : "");
        const u32 songs = t == 0 ? 7 : t == 1 ? 13 : 1;
        for (u32 s = 0; s < songs; ++s) st.songs.push_back({100 * t + s, ~0u, "Song " + std::to_string(s), 1000 * (s + 1)});
        db.soundtracks.push_back(st);
    }
    std::vector<u8> bytes = xbox_soundtracks::build(db);
    check(bytes.size() == 0xca00 + 6 * 0x200, "7 + 13 + 1 songs take 2 + 3 + 1 groups: " + std::to_string(bytes.size()));
    check(bytes[0] == 1 && bytes[4] == 3 && bytes[0x200] == 0x71 && bytes[0x201] == 0x13 && bytes[0x202] == 0x02, "the header and the first soundtrack's magic");
    check(bytes[0xca00] == 0x73 && bytes[0xca01] == 0x10 && bytes[0xca02] == 0x03, "the first song group's magic");
    xbox_soundtracks::database back;
    std::string error;
    check(xbox_soundtracks::parse(bytes, back, error), "ST.DB reads back: " + error);
    check(back.soundtracks.size() == 3 && back.soundtracks[1].songs.size() == 13 && back.soundtracks[1].name == "Soundtrack 1 \xc3\xa9t\xc3\xa9" &&
              back.soundtracks[1].songs[12].name == "Song 12" && back.soundtracks[1].songs[12].id == 112 &&
              back.soundtracks[1].milliseconds == 91000 && back.next_song_id == 201 && back.next_soundtrack_id == 3,
          "soundtracks, songs, names, lengths and the next IDs come back");
    check(back.soundtracks[0].songs[6].group == 1 && back.soundtracks[1].songs[0].group == 2 &&
              xbox_soundtracks::song_file(back.soundtracks[1].songs[0]) == "0000/00000064.wma",
          "groups and file names: " + xbox_soundtracks::song_file(back.soundtracks[1].songs[0]));
    // A long name is cut to 31 characters; a damaged ST.DB is refused.
    db.soundtracks[2].name = std::string(50, 'x');
    bytes = xbox_soundtracks::build(db);
    check(xbox_soundtracks::parse(bytes, back, error) && back.soundtracks[2].name.size() == 31, "names are cut to 31 characters");
    bytes[0] = 7;
    check(!xbox_soundtracks::parse(bytes, back, error), "a wrong header is refused");
    bytes[0] = 1;
    bytes[0x200 + 0x0c] = 99; // a group the file does not hold
    check(!xbox_soundtracks::parse(bytes, back, error), "a missing song group is refused: " + error);
    bytes = xbox_soundtracks::build(db);
    bytes[0xca00 + 8] = 0xff; // the first group's block claiming ID 0x7fffffff, not 0
    bytes[0xca00 + 9] = 0xff;
    bytes[0xca00 + 10] = 0xff;
    bytes[0xca00 + 11] = 0x7f;
    check(!xbox_soundtracks::parse(bytes, back, error) && error.find("own number") != std::string::npos,
          "a group whose ID is not its block's is refused: " + error);
}

void on_a_volume() {
    memory_volume mv(64ull << 20, 512, 32);
    const fatx::times stamps{};
    std::vector<xbox_soundtracks::new_song> songs;
    for (u32 n = 0; n < 8; ++n) songs.push_back({"Song " + std::to_string(n), make_wma(0x161, 2, 44100, 60000 + n, "t")});
    u32 first = 99, second = 99;
    std::string error;
    check(xbox_soundtracks::add(mv.v, "First", songs, stamps, first, error), "a soundtrack is added: " + error);
    songs.resize(2);
    check(xbox_soundtracks::add(mv.v, "Second", songs, stamps, second, error), "a second one: " + error);
    xbox_soundtracks::database db;
    check(xbox_soundtracks::read(mv.v, db, error) && db.soundtracks.size() == 2 && first == 0 && second == 1 &&
              db.soundtracks[0].songs.size() == 8 && db.soundtracks[1].songs[0].group == 2,
          "both are listed, the second in the next group");
    std::vector<u8> file;
    check(mv.v.read("TDATA/FFFE0000/MUSIC/0001/00010000.wma", file) && file == songs[0].bytes, "the second's first song is in its folder, by its ID");
    std::vector<std::string> names;
    check(xbox_soundtracks::export_songs(mv.v, second, [&](const std::string &n, std::span<const u8> b) {
              names.push_back(n);
              return b.size() == songs[0].bytes.size();
          }, error) && names.size() == 2 && names[0] == "01 Song 0.wma",
          "export names the songs in order: " + (names.empty() ? error : names[0]));
    std::vector<xbox_soundtracks::new_song> bad{{"Pro", make_wma(0x162, 2, 44100, 1000, "p")}};
    u32 id = 0;
    check(!xbox_soundtracks::add(mv.v, "Bad", bad, stamps, id, error) && error.find("WMA Pro") != std::string::npos, "a WMA Pro import is refused: " + error);
    check(xbox_soundtracks::remove(mv.v, first, error), "the first is removed: " + error);
    check(xbox_soundtracks::read(mv.v, db, error) && db.soundtracks.size() == 1 && db.soundtracks[0].id == 1 &&
              mv.v.read("TDATA/FFFE0000/MUSIC/0001/00010000.wma", file),
          "the second stays, its files where they were");
    fatx::entry gone;
    check(!mv.v.stat("TDATA/FFFE0000/MUSIC/0000", gone), "the first's folder is gone");
    check(xbox_soundtracks::add(mv.v, "Third", songs, stamps, id, error) && id == 0, "a new one takes the freed ID 0: " + error);
    check(xbox_soundtracks::read(mv.v, db, error) && db.soundtracks.size() == 2 && db.soundtracks[1].songs[0].group == 0 &&
              db.soundtracks[1].songs[0].id == 0 && mv.v.read("TDATA/FFFE0000/MUSIC/0000/00000001.wma", file),
          "and the freed group 0, its songs in folder 0000 again");
    const fatx::check_report report = mv.v.check();
    check(report.clean(), "the volume checks clean");
}

} // namespace

int run_soundtracks() {
    wma();
    database_round_trip();
    on_a_volume();
    return finish("soundtracks");
}

} // namespace fatx_test
