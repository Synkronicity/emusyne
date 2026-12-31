#include "xenos_shader_scan.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

#include "xenos_draw.h"
#include "xenos_ucode.h"

namespace XBOX360::XENOS {
namespace {
// The magics as a host reads them (little-endian), the last byte's bits for the stage and for a memory export aside.
constexpr u32 MAGIC = 0x00112a10, MAGIC_BITS = 0x11000000;
constexpr u32 HEADER_BYTES = 0x24, MOST_VIRTUAL = 0x10000, MOST_PHYSICAL = 0x20000;
// A Direct3D object's BaseFlush as a host reads it, and where a vertex shader's object has its type, pointer and fetches.
constexpr u32 FLUSH = 0x0000ffff, FLUSH_AT = 0x14, OBJECT_VERTEX = 6, OBJECT_TYPE = 0xffef000f, TRAILER = 0x4e4a0000, POINTER_AT = 0x20, FETCHES_AT = 0x44, MOST_LITERALS = 96, MOST_STEPS = 1024;

u32 word(const u8 *at) { return u32(at[0]) << 24 | u32(at[1]) << 16 | u32(at[2]) << 8 | at[3]; }
} // namespace

void shader_scan::look(const u8 *ram, u64 ram_bytes, u64 magic_at, std::vector<found_program> &out) {
    if (magic_at + HEADER_BYTES > ram_bytes) return;
    u8 header[HEADER_BYTES];
    std::memcpy(header, ram + magic_at, sizeof header);
    const bool pixel = !(header[3] & 1);
    const u32 virtual_bytes = word(header + 4), physical_bytes = word(header + 8), description = word(header + 0x18);
    if (virtual_bytes < HEADER_BYTES || virtual_bytes > MOST_VIRTUAL || physical_bytes < 12 || physical_bytes > MOST_PHYSICAL) return;
    if (description < HEADER_BYTES || description % 4 || description + 8 > virtual_bytes || magic_at + virtual_bytes > ram_bytes) return;
    const u32 offset = word(ram + magic_at + description), bytes = word(ram + magic_at + description + 4);
    if (!bytes || bytes % 12 || offset % 4 || offset > physical_bytes || bytes > physical_bytes - offset) return;
    ++containers;
    if (met_again) {
        if (virtual_bytes > ram_bytes - magic_at || physical_bytes > ram_bytes - magic_at - virtual_bytes) return;
        const u8 *code = ram + magic_at + virtual_bytes + offset, *const says = ram + magic_at + description;
        found_program p{pixel, std::vector<u32>(bytes / 4)};
        if (description + 0x10 <= virtual_bytes) p.program_control = word(says + 8), p.context_misc = word(says + 12);
        for (size_t i = 0; i < p.words.size(); ++i) p.words[i] = word(code + 4 * i);
        const u64 hash = shader_hash(pixel, p.words);
        if (!seen.insert(hash).second) return met_again->push_back(hash);
        UCODE::program parsed;
        char why[160];
        if (UCODE::parse(p.words, pixel, parsed, why, sizeof why)) ++programs, out.push_back(std::move(p));
        return;
    }
    if (warm.size() != (ram_bytes >> PAGE_LOG2) + 1) warm.assign((ram_bytes >> PAGE_LOG2) + 1, false), warm_pages = 0;
    if (const u64 page = magic_at >> PAGE_LOG2; !warm[page]) warm[page] = true, ++warm_pages;
    // Its physical part: where the object points, else right behind.
    const u32 pointer = magic_at >= 16 ? word(ram + magic_at - 16) : 0;
    // (The view at E0000000, that of 4 KB pages, begins at RAM's second page.)
    const u64 view = pointer >= 0xe0000000u ? 0x1000 : 0;
    const u64 places[2] = {pointer >= 0xa0000000u ? (pointer & 0x1fffffffu) + view : ~0ull, magic_at + virtual_bytes};
    for (const u64 place : places) {
        if (place > ram_bytes || physical_bytes > ram_bytes - place) continue;
        const u8 *code = ram + place + offset;
        u64 mark = 0xcbf29ce484222325ull ^ (place + offset);
        const auto note = [&](const u8 *from, u32 n) {
            for (u32 i = 0; i < n; i += 4) mark = (mark ^ word(from + i)) * 0x100000001b3ull;
        };
        note(header, sizeof header), note(code, std::min(bytes, 48u)), note(code + bytes - std::min(bytes, 48u), std::min(bytes, 48u));
        if (const auto r = read_at.find(static_cast<u32>(magic_at)); r != read_at.end() && r->second == mark) return;
        found_program p{pixel, std::vector<u32>(bytes / 4)};
        if (description + 0x10 <= virtual_bytes) {
            const u8 *const says = ram + magic_at + description;
            p.program_control = word(says + 8), p.context_misc = word(says + 12);
        }
        for (size_t i = 0; i < p.words.size(); ++i) p.words[i] = word(code + 4 * i);
        const u64 hash = shader_hash(pixel, p.words);
        if (seen.contains(hash)) {
            read_at[static_cast<u32>(magic_at)] = mark;
            return;
        }
        // Read again: a game still writing it leaves one that is neither the old nor the new.
        bool whole = !std::memcmp(header, ram + magic_at, sizeof header);
        for (size_t i = 0; whole && i < p.words.size(); ++i) whole = p.words[i] == word(code + 4 * i);
        UCODE::program parsed;
        char why[160];
        if (!whole || !UCODE::parse(p.words, pixel, parsed, why, sizeof why)) continue;
        seen.insert(hash);
        ++programs;
        out.push_back(std::move(p));
        return;
    }
}

// A vertex shader object's program (look_object): false with why not.
static bool object_program(const u8 *ram, u64 ram_bytes, u64 object, std::vector<u32> &words, u32 &pointer, u64 &mark, const char *&why) {
    // (Its type in the low four bits; Red Dead Redemption's have a flag at bit 20 besides.)
    if (object + FETCHES_AT + 12 > ram_bytes || (word(ram + object) & OBJECT_TYPE) != OBJECT_VERTEX) return why = "no vertex shader's object", false;
    const u32 references = word(ram + object + 4);
    pointer = word(ram + object + POINTER_AT);
    const u32 fetch[3] = {word(ram + object + FETCHES_AT), word(ram + object + FETCHES_AT + 4), word(ram + object + FETCHES_AT + 8)};
    if (!references || references > 0xffff) return why = "its references", false;
    if (pointer < 0xa0000000u || (pointer & 3)) return why = "its pointer", false;
    // (One without a fetch has nothing to be known by.)
    if ((fetch[0] & 31) || !((fetch[0] >> 19) & 1)) return why = "no fetch in its table", false;
    const u64 physical = (pointer & 0x1fffffffu) + (pointer >= 0xe0000000u ? 0x1000 : 0);
    mark = 0xcbf29ce484222325ull ^ pointer;
    for (const u32 w : fetch) mark = (mark ^ w) * 0x100000001b3ull;
    why = "no program behind its literal constants";
    for (u32 literals = 0; literals <= MOST_LITERALS; ++literals) {
        const u64 start = physical + 16ull * literals;
        if (start + 12 > ram_bytes) return false;
        // The control flow: two instructions of 48 bits in three words, until the first block run's address; the code's end, the
        // furthest a run reaches.
        u32 flow = MOST_STEPS, end = 0;
        for (u32 t = 0; t < flow && t < 64 && start + 12ull * (t + 1) <= ram_bytes; ++t) {
            const u32 a = word(ram + start + 12ull * t), b = word(ram + start + 12ull * t + 4), c = word(ram + start + 12ull * t + 8);
            for (const u64 cf : {a | u64{b & 0xffff} << 32, (b >> 16) | u64{c} << 16}) {
                const u32 op = (cf >> 44) & 15;
                if ((op >= 1 && op <= 6) || op == 13 || op == 14) flow = std::min<u32>(flow, cf & 0xfff), end = std::max<u32>(end, (cf & 0xfff) + ((cf >> 12) & 7));
            }
        }
        if (!flow || flow >= 64 || end <= flow || end > MOST_STEPS || start + 12ull * (end + 1) > ram_bytes) continue;
        // (The compiler ends a program with a step behind its last run, and the game loads it with that: zeros, or 4E4A0000 and
        // two words that say which program it is.)
        if (const u32 last = word(ram + start + 12ull * end); last == TRAILER || (!last && !word(ram + start + 12ull * end + 4) && !word(ram + start + 12ull * end + 8))) ++end;
        bool holds = false;
        for (u32 t = flow; t < end && !holds; ++t)
            holds = word(ram + start + 12ull * t) == fetch[0] && word(ram + start + 12ull * t + 4) == fetch[1] && word(ram + start + 12ull * t + 8) == fetch[2];
        if (!holds) {
            why = "a control flow, but not the table's fetch in its code";
            continue;
        }
        words.resize(3 * size_t{end});
        for (size_t i = 0; i < words.size(); ++i) words[i] = word(ram + start + 4 * i);
        UCODE::program parsed;
        static char said[160];
        if (!UCODE::parse(words, false, parsed, said, sizeof said)) {
            why = said;
            continue;
        }
        // Read again, as a container's is.
        bool whole = word(ram + object + POINTER_AT) == pointer;
        for (size_t i = 0; whole && i < words.size(); ++i) whole = words[i] == word(ram + start + 4 * i);
        return whole ? true : (why = "it changed while it was read", false);
    }
    return false;
}

void shader_scan::look_object(const u8 *ram, u64 ram_bytes, u64 flush_at, std::vector<found_program> &out) {
    if (flush_at < FLUSH_AT) return;
    const u64 object = flush_at - FLUSH_AT;
    if (object + 4 > ram_bytes || (word(ram + object) & OBJECT_TYPE) != OBJECT_VERTEX) return;
    if (const auto r = read_at.find(static_cast<u32>(object)); r != read_at.end() && r->second == (u64{word(ram + object + POINTER_AT)} << 32 | word(ram + object + FETCHES_AT + 4))) return;
    found_program p{};
    u32 pointer = 0;
    u64 mark = 0;
    const char *why = nullptr;
    if (!object_program(ram, ram_bytes, object, p.words, pointer, mark, why)) return;
    if (warm.size() != (ram_bytes >> PAGE_LOG2) + 1) warm.assign((ram_bytes >> PAGE_LOG2) + 1, false), warm_pages = 0;
    if (const u64 page = object >> PAGE_LOG2; !warm[page]) warm[page] = true, ++warm_pages;
    read_at[static_cast<u32>(object)] = u64{pointer} << 32 | word(ram + object + FETCHES_AT + 4);
    ++objects;
    // Known by its words without the two that say which program it is: Red Dead Redemption has thousands of objects whose
    // programs differ in those alone, one form all of them, and each handed over is parsed by the renderer.
    u64 known = shader_hash(false, p.words);
    if (const size_t n = p.words.size(); n >= 3 && p.words[n - 3] == TRAILER) {
        std::vector<u32> plain = p.words;
        plain[n - 2] = plain[n - 1] = 0;
        known = shader_hash(false, plain);
    }
    if (!seen.insert(known).second) return;
    ++programs;
    out.push_back(std::move(p));
}

void shader_scan::look_on_disc(std::span<const u8> image, u64 from, u64 end, std::vector<found_program> &out, std::vector<u64> &again) {
    met_again = &again;
    look_at(image.data(), image.size(), from & ~u64{3}, std::min<u64>(end, image.size()) & ~u64{3}, out);
    met_again = nullptr;
}

void shader_scan::look_at(const u8 *ram, u64 ram_bytes, u64 from, u64 end, std::vector<found_program> &out) {
    constexpr u32 RUN = 256; // words looked at together: nearly every run has none
    while (from < end) {
        const u32 n = static_cast<u32>(std::min<u64>(RUN, (end - from) / 4));
        u32 words[RUN];
        std::memcpy(words, ram + from, size_t{n} * 4);
        u32 any = 0;
        for (u32 i = 0; i < n; ++i) any |= (words[i] & ~MAGIC_BITS) == MAGIC || words[i] == FLUSH;
        if (any)
            for (u32 i = 0; i < n; ++i) {
                if ((words[i] & ~MAGIC_BITS) == MAGIC) look(ram, ram_bytes, from + 4ull * i, out);
                else if (words[i] == FLUSH) look_object(ram, ram_bytes, from + 4ull * i, out);
            }
        from += 4ull * n;
    }
}

bool shader_scan::step(const u8 *ram, u64 ram_bytes, u64 bytes, std::vector<found_program> &out) {
    if (!at) containers = programs = objects = 0;
    const u64 end = std::min(ram_bytes & ~3ull, at + (bytes & ~3ull));
    if (at < end) look_at(ram, ram_bytes, at, end, out), at = end;
    if (at < (ram_bytes & ~3ull)) return false;
    at = 0;
    return true;
}

void shader_scan::look_again(const u8 *ram, u64 ram_bytes, std::vector<found_program> &out) {
    const size_t before = out.size();
    // (The list as it is now: what is found adds to it.)
    std::vector<u32> pages;
    for (u32 p = 0; p < warm.size(); ++p)
        if (warm[p] || (p && warm[p - 1])) pages.push_back(p);
    for (const u32 p : pages) look_at(ram, ram_bytes, u64{p} << PAGE_LOG2, std::min<u64>(ram_bytes & ~3ull, u64{p + 1} << PAGE_LOG2), out);
    found_again += out.size() - before;
}

std::string explain_missed(const u8 *ram, u64 ram_bytes, const std::vector<u32> &words) {
    std::string out;
    char line[256];
    std::vector<u64> places;
    if (words.size() < 3) return "too short";
    const auto here = [&](u64 a) {
        for (size_t i = 0; i < words.size(); ++i)
            if (word(ram + a + 4 * i) != words[i]) return false;
        return true;
    };
    for (u64 a = 0; a + 4 * words.size() <= ram_bytes; a += 4)
        if (word(ram + a) == words[0] && here(a)) places.push_back(a);
    std::snprintf(line, sizeof line, "its %zu words at %zu places", words.size(), places.size());
    out += line;
    for (size_t p = 0; p < places.size() && p < 4; ++p) {
        const u64 at = places[p];
        std::snprintf(line, sizeof line, "; %08llx:", static_cast<unsigned long long>(at));
        out += line;
        u32 covers = 0;
        for (u64 m = 0; m + HEADER_BYTES <= ram_bytes; m += 4) {
            u32 raw;
            std::memcpy(&raw, ram + m, 4);
            if ((raw & ~MAGIC_BITS) != MAGIC) continue;
            const u32 virtual_bytes = word(ram + m + 4), physical_bytes = word(ram + m + 8), description = word(ram + m + 0x18), pointer = m >= 16 ? word(ram + m - 16) : 0;
            const u64 by = pointer >= 0xa0000000u ? (pointer & 0x1fffffffu) + (pointer >= 0xe0000000u ? 0x1000 : 0) : ~0ull, behind = m + virtual_bytes;
            const bool pointed = by <= at && at < by + physical_bytes, follows = behind <= at && at < behind + physical_bytes;
            const u32 offset = description + 8 <= virtual_bytes && m + description + 8 <= ram_bytes ? word(ram + m + description) : ~0u,
                      bytes = offset != ~0u ? word(ram + m + description + 4) : 0;
            const bool same_size = bytes == words.size() * 4;
            if (!pointed && !follows && !(same_size && covers < 3)) continue;
            if (pointed || follows || same_size) {
                std::snprintf(line, sizeof line, " [%s container %08llx magic %02x virtual %x physical %x description %x code %x+%x pointer %08x]",
                              pointed ? "pointed" : follows ? "followed" : "same size", static_cast<unsigned long long>(m), ram[m + 3], virtual_bytes, physical_bytes, description,
                              offset, bytes, pointer);
                out += line;
                if (++covers >= 5) break;
            }
        }
        // Any word that points at it, or just before it.
        u32 pointers = 0;
        for (u64 a = 0; a + 4 <= ram_bytes && pointers < 4; a += 4) {
            const u32 v = word(ram + a);
            if (v < 0xa0000000u && v >= 0x20000000u) continue;
            const u64 to = (v & 0x1fffffffu) + (v >= 0xe0000000u ? 0x1000 : 0);
            if (to > at || at - to > 0x400 || (v & 3)) continue;
            std::snprintf(line, sizeof line, " <%08llx holds %08x, before it %08x %08x %08x %08x, after it %08x %08x %08x %08x>", static_cast<unsigned long long>(a), v,
                          a >= 16 ? word(ram + a - 16) : 0, a >= 12 ? word(ram + a - 12) : 0, a >= 8 ? word(ram + a - 8) : 0, a >= 4 ? word(ram + a - 4) : 0,
                          word(ram + a + 4), word(ram + a + 8), word(ram + a + 12), word(ram + a + 16));
            out += line;
            ++pointers;
        }
    }
    return out;
}

} // namespace XBOX360::XENOS
