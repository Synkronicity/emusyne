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
constexpr title_fix jc2_fixes[] = {{"a near move waits for the last far move's pieces of the world", jc2_sites}};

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
