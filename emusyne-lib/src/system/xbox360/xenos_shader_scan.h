#pragma once
#include <span>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "helpers/int.h"

// A game's shader programs, found in its memory while it loads, before it draws with them.
//
// A disc or an update keeps its shaders its engine's own way, often compressed; but the game unpacks them and has Direct3D
// make its objects of them as it loads. Those hold the compiled shader's container of the XDK, whatever the engine: +0 its
// magic (102A1100 a pixel shader, 102A1101 a vertex shader; 10h more for one that writes memory), +4 the bytes of its virtual part (this header, the constants
// by name), +8 those of its physical part (literal constants, then the code), +18h the offset of the program's description
// in the virtual part, whose first two words are the code's offset in the physical part and its bytes. In an object the
// word 16 bytes before the magic points at the physical part, in one of the views of RAM at A0000000-FFFFFFFF; in a file
// read whole the physical part follows the virtual one. (Found in the 17559 system's memory with Far Cry 3 and Deus Ex: Human
// Revolution at their loading screens: 89 and 93% of the pixel programs they went on to draw with came out word for word.
// A vertex program is written over when it is bound, its fetches made for the vertices' layout, so it is not the one drawn with;
// but Rise of the Tomb Raider's memory exports are.)
//
// Other games' Direct3D keeps no container with a vertex shader's object (Just Cause 2, Dragon's Dogma, Mirror's Edge): the
// object is its resource header (+0 the type, 6; +4 the references; +14h FFFF0000), +20h a pointer to the physical part alone,
// and from +44h the program's fetch instructions as loaded, three words each. The code stands behind the literal constants
// there, four words each, their number nowhere near: it is where a program begins that holds the first of those fetches and
// parses to its end, the end by its control flow's block runs and the step of zeros the compiler puts behind the last (the
// game loads it with that step). Vertex programs known by their form before their first draw, a first start's first minutes:
// Just Cause 2 10 of 81, with these 71 of 82; Dragon's Dogma 10 of 244, 123 of 199; Mirror's Edge 16 of 44, 90 of 99.
// Red Dead Redemption's objects have a flag beside the type, and its programs end with 4E4A0000 and two words that Direct3D
// writes anew for each bound one (UCODE::open_layout_of leaves them out of the form): 12 of 249, with both 181 of 189.
// (Saints Row IV's and Unreal Engine 3's stay unknown: there a bound program differs from the stored one in more.)
namespace XBOX360::XENOS {

struct found_program {
    bool pixel{};
    std::vector<u32> words; // as the command processor would load them, in the host's byte order
    // From its description: SQ_PROGRAM_CNTL and SQ_CONTEXT_MISC as Direct3D sets them for it (the interpolators, the register of the
    // generated parameters; Far Cry 3: right for 318 of 343 pixel programs it drew with).
    u32 program_control{}, context_misc{};
};

// A pass over RAM in pieces, read beside the running machine: what is torn is not taken (each program is read twice and must
// parse to its end), and is there again in the next pass.
struct shader_scan {
    // The next `bytes` of the pass, from where the last piece ended: programs not found before are appended to `out`.
    // True at RAM's end: the next piece begins a new pass.
    bool step(const u8 *ram, u64 ram_bytes, u64 bytes, std::vector<found_program> &out);
    // A look at the places alone where containers have been met, a page of 64 KB each and the one behind it: a game makes its
    // objects in the same heaps again and again. A pass over all of RAM is 0.1 s of work, this one some ms, so it can come often.
    void look_again(const u8 *ram, u64 ram_bytes, std::vector<found_program> &out);
    // All of a file's image.
    void look_through(std::span<const u8> image, std::vector<found_program> &out) { look_at(image.data(), image.size(), 0, image.size() & ~size_t{3}, out); }
    // A part of a disc's image, where a container's code stands right behind it. `again`: the hash of each met once more.
    void look_on_disc(std::span<const u8> image, u64 from, u64 end, std::vector<found_program> &out, std::vector<u64> &again);
    // Another image from here on (one inflated from the disc's): what was read where was the last one's.
    void forget_places() { read_at.clear(); }
    // Pages it looks at, and programs found by it since the shader_scan was made.
    u32 warm_pages{};
    u64 found_again{};
    // Containers met and programs read in this pass, for the report.
    u32 containers{}, programs{}, objects{}; // (objects: Direct3D vertex shader objects with no container)

private:
    u64 at{};
    std::unordered_set<u64> seen;
    static constexpr u32 PAGE_LOG2 = 16;
    std::vector<bool> warm; // by page: a container met there
    // What stood where a program known by now was read: its header, its code's place and ends. Unchanged, it is not read again.
    std::unordered_map<u32, u64> read_at;
    std::vector<u64> *met_again{}; // look_on_disc's
    void look_at(const u8 *ram, u64 ram_bytes, u64 from, u64 end, std::vector<found_program> &out);
    void look(const u8 *ram, u64 ram_bytes, u64 magic_at, std::vector<found_program> &out);
    void look_object(const u8 *ram, u64 ram_bytes, u64 flush_at, std::vector<found_program> &out);
};

// Where a program a pass did not find is in RAM, and what stands round it: for a report (a test's).
std::string explain_missed(const u8 *ram, u64 ram_bytes, const std::vector<u32> &words);

} // namespace XBOX360::XENOS
