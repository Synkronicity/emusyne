// A game's shader programs found in its memory (system/xbox360/xenos_shader_scan): Direct3D objects and whole files in a made-up
// RAM, and what must not be taken. With a RAM dump (XBOX360_RAM_DUMP_AT_END) as its argument: what a pass over it finds, and
// with a game's shader pack after it, how many of the programs the game drew with.
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "system/xbox360/gpu/xenos_draw.h"
#include "system/xbox360/gpu/xenos_shader_scan.h"

namespace {
namespace X = XBOX360::XENOS;
int failures = 0;
void check(bool ok, const char *what) {
    if (ok) return;
    std::printf("FAILED: %s\n", what);
    ++failures;
}
std::vector<u8> read_file(const char *path) {
    std::ifstream f(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(f), {}};
}
void put(std::vector<u8> &ram, size_t at, u32 v) {
    for (u32 i = 0; i < 4; ++i) ram[at + i] = static_cast<u8>(v >> (24 - 8 * i));
}
// The least program: one exec, the last, of one ALU step (its control flow a pair of 48 bits, 3 words: the exec's address and
// count, its kind in the top 4 bits; then the step's 3): `tag` a source register, so programs differ.
std::vector<u32> program(u32 tag) { return {0x00001001u, 0x00002000u, 0u, 0xc8010000u, 0u, 0xe2000000u | ((tag & 0x3f) << 16)}; }
constexpr u32 VIRTUAL = 0x40, DESCRIPTION = 0x28;
void container(std::vector<u8> &ram, size_t at, bool pixel, u32 offset, u32 code_bytes) {
    put(ram, at, pixel ? 0x102a1100u : 0x102a1101u);
    put(ram, at + 4, VIRTUAL), put(ram, at + 8, offset + code_bytes), put(ram, at + 0x18, DESCRIPTION);
    put(ram, at + DESCRIPTION, offset), put(ram, at + DESCRIPTION + 4, code_bytes);
}
void code(std::vector<u8> &ram, size_t at, const std::vector<u32> &words) {
    for (size_t i = 0; i < words.size(); ++i) put(ram, at + 4 * i, words[i]);
}
std::vector<X::found_program> pass(X::shader_scan &scan, const std::vector<u8> &ram, u64 piece) {
    std::vector<X::found_program> out;
    while (!scan.step(ram.data(), ram.size(), piece, out)) {}
    return out;
}

int dump(const char *ram_path, const char *pack_path) {
    const std::vector<u8> ram = read_file(ram_path);
    X::shader_scan scan;
    const auto from = std::chrono::steady_clock::now();
    const auto found = pass(scan, ram, 4u << 20);
    const auto ms = [](auto d) { return std::chrono::duration<double, std::milli>(d).count(); };
    const double first = ms(std::chrono::steady_clock::now() - from);
    size_t pixels = 0;
    for (const auto &p : found) pixels += p.pixel;
    std::printf("%zu MB: %u containers, %zu programs (%zu pixel) in %.1f ms", ram.size() >> 20, scan.containers, found.size(), pixels, first);
    const auto again = std::chrono::steady_clock::now();
    const size_t more = pass(scan, ram, 4u << 20).size();
    std::printf("; a second pass %zu in %.1f ms\n", more, ms(std::chrono::steady_clock::now() - again));
    if (!pack_path) return 0;
    const std::vector<u8> pack = read_file(pack_path);
    std::unordered_set<u64> hashes;
    for (const auto &p : found) hashes.insert(X::shader_hash(p.pixel, p.words));
    u32 count = 0, drawn[2]{}, had[2]{};
    std::memcpy(&count, pack.data() + 8, 4);
    size_t at = 24;
    for (u32 i = 0; i < count && at + 8 <= pack.size(); ++i) {
        u32 head[2];
        std::memcpy(head, pack.data() + at, 8);
        std::vector<u32> words(head[1]);
        std::memcpy(words.data(), pack.data() + at + 8, size_t{head[1]} * 4);
        at += 8 + size_t{head[1]} * 4;
        ++drawn[head[0] & 1], had[head[0] & 1] += hashes.contains(X::shader_hash(head[0] & 1, words));
    }
    std::printf("of the pack's: %u of %u pixel programs, %u of %u vertex programs\n", had[1], drawn[1], had[0], drawn[0]);
    return 0;
}
} // namespace

int main(int argc, char **argv) {
    if (argc > 1) return dump(argv[1], argc > 2 ? argv[2] : nullptr);
    XBOX360::XENOS::UCODE::program parsed;
    char why[160];
    why[0] = 0;
    const bool parses = XBOX360::XENOS::UCODE::parse(program(1), true, parsed, why, sizeof why);
    if (!parses) std::printf("(%s)\n", why);
    check(parses, "the made-up program parses");
    std::vector<u8> ram(1u << 20);
    // A Direct3D object, its code elsewhere, behind literal constants; the pointer in the uncached view.
    container(ram, 0x1010, true, 0x40, 24), put(ram, 0x1000, 0xa0008000u), code(ram, 0x8040, program(1));
    // A vertex shader's file, whole.
    container(ram, 0x20000, false, 0, 24), code(ram, 0x20000 + VIRTUAL, program(2));
    // The same program in a second object: once.
    container(ram, 0x3010, true, 0, 24), put(ram, 0x3000, 0xc0009000u), code(ram, 0x9000, program(1));
    // Not to be taken: a size that is no program's, a description outside, a pointer past RAM and nothing behind it, bytes that do
    // not parse, and the magic alone at the very end.
    container(ram, 0x40000, true, 0, 20), container(ram, 0x41000, true, 0, 24), put(ram, 0x41000 + 0x18, 0x3c);
    container(ram, 0x42010, true, 0, 24), put(ram, 0x42000, 0xbff00000u);
    put(ram, ram.size() - 4, 0x102a1100u);
    X::shader_scan scan;
    auto found = pass(scan, ram, 0x1234);
    check(found.size() == 2, "two programs, whatever the pieces");
    check(found.size() == 2 && found[0].pixel && found[0].words == program(1), "the object's, read where it points, past its constants");
    check(found.size() == 2 && !found[1].pixel && found[1].words == program(2), "the file's, read behind its header");
    check(pass(scan, ram, 1u << 16).empty(), "a second pass finds nothing new");
    container(ram, 0x50010, true, 0, 24), put(ram, 0x50000, 0xa000a000u), code(ram, 0xa000, program(3));
    found = pass(scan, ram, ram.size());
    check(found.size() == 1 && found[0].words == program(3), "one made since is found");
    // The view at E0000000 begins at RAM's second page.
    container(ram, 0x60010, true, 0x40, 24), put(ram, 0x60000, 0xe000b000u), code(ram, 0xc040, program(4));
    container(ram, 0x61010, false, 0, 24), put(ram, 0x61000, 0xfff0d000u), code(ram, 0xe000, program(5));
    found = pass(scan, ram, ram.size());
    check(found.size() == 1 && found[0].pixel && found[0].words == program(4), "one in the view of 4 KB pages, a page further on; none past RAM");
    // A vertex shader that writes memory has a bit more in its magic.
    container(ram, 0x70010, false, 0, 24), put(ram, 0x70010, 0x102a1111u), put(ram, 0x70000, 0xa000f000u), code(ram, 0xf000, program(6));
    found = pass(scan, ram, ram.size());
    check(found.size() == 1 && !found[0].pixel && found[0].words == program(6), "a memory export's");
    // Between passes, the pages where some were met and the one behind each: an object made over another there, one made anew, and not
    // one elsewhere, which the next pass finds.
    const auto look_again = [&] {
        std::vector<X::found_program> out;
        scan.look_again(ram.data(), ram.size(), out);
        return out;
    };
    check(look_again().empty() && scan.warm_pages == 6, "a look at the places they come at: nothing new");
    container(ram, 0x1010, true, 0x20, 24), put(ram, 0x1000, 0xa0010000u), code(ram, 0x10020, program(7));
    container(ram, 0x80010, true, 0, 24), put(ram, 0x80000, 0xa0011000u), code(ram, 0x11000, program(8));
    container(ram, 0xb0010, true, 0, 24), put(ram, 0xb0000, 0xa0012000u), code(ram, 0x12000, program(9));
    found = look_again();
    check(found.size() == 2 && found[0].words == program(7) && found[1].words == program(8) && scan.found_again == 2, "a look: the object made anew and the one behind");
    // The same object, only its code another: seen by what its ends hold.
    code(ram, 0x10020, program(10));
    found = look_again();
    check(found.size() == 1 && found[0].words == program(10), "a look: new code under an old header");
    found = pass(scan, ram, ram.size());
    check(found.size() == 1 && found[0].words == program(9), "the pass: the one in a page of its own");
    if (failures) {
        std::printf("%d failure(s)\n", failures);
        return 1;
    }
    std::printf("xenos shader scan: all passed\n");
    return 0;
}
