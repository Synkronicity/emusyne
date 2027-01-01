#include "xbox360_titles.h"

#include <algorithm>
#include <cstdio>
#include <iterator>

#include "xbox360_bus.h"

namespace XBOX360 {

namespace {
constexpr u32 NOP = 0x60000000;

// Just Cause 2: a move of the world to a new place (8222DC58) notes the pieces of it there that are still to be loaded, and stays
// under way until they are (82236240, state 4). A move marked near (r5 = 1) skips the note, and so waits for the last far move's.
// The opening makes that far move at its helicopter, which flies on while the opening's own files load, and notes a piece there
// that is dropped again on the way to the fall: the LOADING after the gunner is caught then waits for it without end. Measured, from
// the end of the respawn's move to the far move: 5.6 to 7.2 s and it hung, 9.2 and 9.5 s (native code of the first pass alone,
// slower) and it went on, nothing being noted; by the helicopter's way it is out of the piece after some 8.7 s. A disc of 12 or 4 MB
// a second hung too, and head times of 25 to 145 ms a jump leave the wait at 6.0 s: the processor's pace sets it. A console's own
// time is not measured. The fix: the branch past the note is gone, and every move makes its own.
// The address is the plain disc's (media 57290BAA, version 1). The title update needs no fix: it has the same function at 822A2488,
// built without optimization, with a call the disc has not (822A2590) that empties the list of pieces at every move. The fix does not
// go in there, and the log says so. (Not to be looked for by its words: the disc has the same three in another function, 82696D70,
// and the update has them there alone.)
constexpr u32 jc2_note_was[] = {0x576B063E, 0x2B0B0000, 0x409A003C}, jc2_note_now[] = {0x576B063E, 0x2B0B0000, NOP};
constexpr code_site jc2_sites[] = {{0x8222DD1C, jc2_note_was, jc2_note_now}};

// Just Cause 2: its sound library opens and reads files through four calls of the game's (open 826805D0, close 8267A278, read
// 826808D0, seek 82680A18). A bank of sounds lies in an archive (its handle is an object of the archive's, and the file's user data is
// the archive's hash) or on the disc (the handle is the game's file object, with no user data). Which of the two is one byte for the
// whole game (83032F5E), set around the making of a sound (82670488, 82670500) with no lock, while two of the game's threads make
// sounds and the library's own thread opens the streams of speech. Two things go wrong:
// - One thread has made its sound and clears the byte while another is still reading its archive: that one's next call takes the
//   archive's object for a file object, and the word at its start (its virtual table) for the C library's FILE. The game stops with
//   kernel bug check 1E, a write to 8208C8E8 in RtlEnterCriticalSection, at the first loading picture. Seen in 2 of 42 starts; the
//   byte held at 0 for seek stopped a start the same way.
// - The library's thread opens Dialog_Mission Specific_eng.fsb, which lies on the disc, while the byte is set for another thread's
//   bank: it is looked for in the archives alone and not found. In 3 of 6 starts, one or two of its three streams.
// How often a console does either is not measured. The fix leaves the byte unread: open looks in the archives, then on the disc as
// the library does with the byte clear (the name kept in a word of open's frame that nothing uses; 8261A020 asked for a file, not for
// one of the .arc files), and sets the user data to 0 for a file of the disc's, in place of a store to a string it has done with;
// close, read and seek go by the user data. Addresses of the plain disc (media 57290BAA, version 1).
// The title update (version 1's) has the same four functions, word for word but for what they call and where the byte lies (833A92EE):
// open 829B7720, close 829B13C0, read 829B7A20, seek 829B7B68. The same words go in there.
constexpr u32 jc2_kind_was[] = {0x894B2F5E}; // lbz r10,0x2F5E(r11)
constexpr u32 jc2_open_name_was[] = {0x3D608303}, jc2_open_name_now[] = {0x9061009C};                             // stw r3,156(r1)
constexpr u32 jc2_open_kind_was[] = {0x894B2F5E, 0x2B0A0000, 0x419A0218}, jc2_open_kind_now[] = {NOP, NOP, NOP};  // the branch to the disc's
constexpr u32 jc2_open_miss_was[] = {0x38600017, 0x38210120}, jc2_open_miss_now[] = {0x8081009C, 0x48000008};     // lwz r4,156(r1); b 82680810
constexpr u32 jc2_open_disc_was[] = {0x38C00001}, jc2_open_disc_now[] = {0x38C00000};                             // li r6,1 -> li r6,0
constexpr u32 jc2_open_data_was[] = {0x93210074}, jc2_open_data_now[] = {0x933C0000};                             // stw r25,0(r28), r25 being 0
constexpr u32 jc2_close_now[] = {0x7C8A2378}, jc2_read_now[] = {0x7CEA3B78}, jc2_seek_now[] = {0x7CAA2B78};       // mr r10 from r4, r7, r5
constexpr code_site jc2_close_sites[] = {{0x8267A294, jc2_kind_was, jc2_close_now}};
constexpr code_site jc2_file_sites[] = {
    {0x826805DC, jc2_open_name_was, jc2_open_name_now}, {0x826805F0, jc2_open_kind_was, jc2_open_kind_now},
    {0x82680804, jc2_open_miss_was, jc2_open_miss_now}, {0x82680848, jc2_open_data_was, jc2_open_data_now},
    {0x82680860, jc2_open_disc_was, jc2_open_disc_now}, {0x826808F0, jc2_kind_was, jc2_read_now},
    {0x82680A30, jc2_kind_was, jc2_seek_now},
};
constexpr u32 jc2_update_kind_was[] = {0x894B92EE}, jc2_update_open_name_was[] = {0x3D60833B};
constexpr u32 jc2_update_open_kind_was[] = {0x894B92EE, 0x2B0A0000, 0x419A0218};
constexpr code_site jc2_update_close_sites[] = {{0x829B13DC, jc2_update_kind_was, jc2_close_now}};
constexpr code_site jc2_update_file_sites[] = {
    {0x829B772C, jc2_update_open_name_was, jc2_open_name_now}, {0x829B7740, jc2_update_open_kind_was, jc2_open_kind_now},
    {0x829B7954, jc2_open_miss_was, jc2_open_miss_now}, {0x829B7998, jc2_open_data_was, jc2_open_data_now},
    {0x829B79B0, jc2_open_disc_was, jc2_open_disc_now}, {0x829B7A40, jc2_update_kind_was, jc2_read_now},
    {0x829B7B80, jc2_update_kind_was, jc2_seek_now},
};
constexpr title_fix jc2_fixes[] = {
    {"a near move waits for the last far move's pieces of the world", jc2_sites},
    {"a sound file is closed as the kind another thread's is", jc2_close_sites},
    {"a sound file is opened and read as the kind another thread's is", jc2_file_sites},
    {"a sound file is closed as the kind another thread's is (title update)", jc2_update_close_sites},
    {"a sound file is opened and read as the kind another thread's is (title update)", jc2_update_file_sites},
};

struct title_entry {
    u32 id;
    const char *name;
    title_quirks quirks;
};
constexpr title_entry titles[] = {
    {0x534307E7, "Just Cause 2", {.fixes = jc2_fixes}},
    // Its loader's DRM check reads past a one-byte chunk when its 1 MB stream buffer fills to the brim between drains (reads at once).
    {0x535107FA, "Deus Ex: Human Revolution - Director's Cut", {.drive_timing = 2}},
    // Its streamer's decompression feed (8246a490) copies each piece of a compressed blob to the start of its buffer, not after the
    // last, so a blob that comes in two pieces loses its size word to the second's first bytes and waits for gigabytes that never
    // come: every thread idle at frame ~2,775 (its stream in state 5, 0x230 bytes in, none wanted). Reads at once split blobs (3 of 4
    // runs with storage interrupts taken at the site); at the drive's own pace, none in 4.
    {0x53510802, "Tomb Raider (2013)", {.drive_timing = 2}},
    // It copies its disc to the disk's cache partition as it is played, 4 KB a command with a SHA-1 of each, in bursts of some 700 on
    // its main thread, each command given as the one before it ends: 54 ms of system code within one picture of 98 ms, three times a
    // second. With a drive's time between them the thread does its other work meanwhile, and the burst lies over more pictures (the
    // walk to Armadillo: 22-25 pictures a second at none, 29 at 200 us, the longest picture 133 ms and 50-67; the loading before it no
    // longer). Not for all: Halo 3 copies a map the same way and waits for it, its first level 8 s at none and 27 at 200 us (on an M4).
    {0x5454082B, "Red Dead Redemption", {.disk_us = 200}},
    // It resolves each picture into the buffer on screen and waits for the GPU alone: 70 to 90 a second on a Steam Deck, the GPU full.
    {0x5841096A, "Hydro Thunder Hurricane", {.pictures_a_vblank = 1}},
};

constexpr bool title_ids_unique() {
    for (size_t a = 0; a < std::size(titles); ++a)
        for (size_t b = a + 1; b < std::size(titles); ++b)
            if (titles[a].id == titles[b].id) return false;
    return true;
}
static_assert(title_ids_unique(), "a title ID has two rows in titles[]");
constexpr bool sites_whole() {
    for (const title_entry &t : titles)
        for (const title_fix &f : t.quirks.fixes)
            for (const code_site &s : f.sites)
                if (s.was.empty() || s.was.size() != s.now.size() || (s.address & 3) || s.address >> 12 != f.sites[0].address >> 12 ||
                    (s.address & 0xfff) + 4 * s.was.size() > 0x1000)
                    return false;
    return true;
}
static_assert(sites_whole(), "a code_site's words before and after differ in number, its address is no word's, or a fix's sites are not in one 4 KB page");
} // namespace

title_quirks quirks_of(u32 title_id) {
    for (const title_entry &t : titles)
        if (t.id == title_id) return t.quirks;
    return {};
}

// What the title put in (disc_title_id: a disc's, or a package's from the hard drive) needs; 0: nothing. The caller applies the
// drive's timing.
void core::take_title_quirks() {
    const title_quirks quirks = quirks_of(disc_title_id);
    title_drive_timing = quirks.drive_timing;
    title_disk_us = quirks.disk_us;
    title_pictures_a_vblank.store(quirks.pictures_a_vblank, std::memory_order_relaxed);
    // XBOX360_TITLE_FIXES=0 (a test's): the game's code as its disc has it.
    title_fixes = test_env("XBOX360_TITLE_FIXES") && test_env("XBOX360_TITLE_FIXES")[0] == '0' ? std::span<const title_fix>{} : quirks.fixes;
    title_fixes_made.store(0, std::memory_order_relaxed);
    title_fixes_from = frames;
}

// Before the first word of a page's code is read, on the thread that has just fetched from it (scan_code_page): no block or trace
// holds the old words, nothing of the page runs yet, and the thread's TLB says whether the page is the site's. (At a frame's end
// that was a matter of luck: a TLB is a core's own, and holds a page while the core uses it.)
void core::apply_title_fixes(u32 page) {
    const u64 base = u64{page} << 12;
    const auto words = [&](const code_site &s) { return reinterpret_cast<u32 *>(ram + base + (s.address & 0xfff)); };
    for (size_t i = 0; i < title_fixes.size(); ++i) {
        const title_fix &fix = title_fixes[i];
        if (!std::ranges::all_of(fix.sites, [&](const code_site &s) {
                for (size_t n = 0; n < s.was.size(); ++n)
                    if (__builtin_bswap32(__atomic_load_n(words(s) + n, __ATOMIC_RELAXED)) != s.was[n]) return false;
                const translation at = translate(s.address, access::fetch);
                return at.what == translation::kind::ram && at.physical == base + (s.address & 0xfff);
            }))
            continue;
        for (const code_site &s : fix.sites)
            for (size_t n = 0; n < s.now.size(); ++n)
                if (s.now[n] != s.was[n]) __atomic_store_n(words(s) + n, __builtin_bswap32(s.now[n]), __ATOMIC_RELEASE);
        title_fixes_made.fetch_add(1, std::memory_order_relaxed);
        std::fprintf(stderr, "[xbox360] title %08X: its code fixed: %s (frame %llu)\n", disc_title_id, fix.what, static_cast<unsigned long long>(frames));
    }
}

} // namespace XBOX360
