// Xenos's command processor (system/xbox360/xenos_cp.h), set up as the 1888 kernel sets it (a 32 KB
// ring, the read pointer written back with swap mode 2, the micro-engine released) and fed PM4
// packets as Direct3D writes them: register writes, an indirect buffer, MEM_WRITE, scratch
// writeback, a coherency request, and a WAIT_REG_MEM that holds the ring until memory changes.
#include <algorithm>
#include <cstdio>
#include <vector>

#include "system/xbox360/xenos_cp.h"

namespace {

int failures = 0;
void check(bool ok, const char *what) {
    if (!ok) {
        ++failures;
        std::printf("FAIL: %s\n", what);
    }
}

namespace REG = XBOX360::XENOS::REG;
char why[240];
std::vector<u8> ram(1u << 20);
constexpr u32 RING = 0x10000, RPTR_AT = 0x8000, IB = 0x20000, SCRATCH = 0x9000;

void put(u32 at, u32 v) { // as the CPU stores it: big-endian
    for (u32 i = 0; i < 4; ++i) ram[at + i] = static_cast<u8>(v >> (24 - 8 * i));
}
u32 get(u32 at) { return u32{ram[at]} << 24 | u32{ram[at + 1]} << 16 | u32{ram[at + 2]} << 8 | ram[at + 3]; }

bool mmio(XBOX360::XENOS::core &cp, u32 index, u32 value) {
    bool handled = false;
    const bool ok = cp.mmio(index, true, value, handled, why, sizeof why);
    if (!ok) std::printf("refused: %s\n", why);
    return ok && handled;
}
u32 mmio_read(XBOX360::XENOS::core &cp, u32 index) {
    bool handled = false;
    u32 v = 0;
    if (!cp.mmio(index, false, v, handled, why, sizeof why)) std::printf("refused: %s\n", why);
    return v;
}

u32 type0(u32 reg, u32 count) { return ((count - 1) << 16) | reg; }
u32 type3(u32 op, u32 count) { return 0xc0000000u | ((count - 1) << 16) | (op << 8); }

// The pictures of surfaces resolved in EDRAM strips, each strip to its own first tile's address.
void strip_tests() {
    using namespace XBOX360::XENOS;
    constexpr u32 AT = 0x13884000, BAND = 11 * 40 * 4096; // 352 rows of a surface 1280 wide
    const auto resolve = [](std::vector<pending_surface> &list, u32 at, u32 pitch, u32 height, u32 w, u32 h, bool band = false) {
        pending_surface p;
        const u32 across = pitch / 32;
        p.begin = at, p.end = at + (((h + 31) / 32 - 1) * across + (band ? across : (w + 31) / 32)) * 4096;
        p.pitch = pitch, p.height = height, p.rect_w = w, p.rect_h = h, p.endian = 2, p.picture = p.kept = p.gpu = true;
        const strip_place strip = place_strip(list, p);
        note_rects(list, p, strip);
        std::erase_if(list, [&](const pending_surface &q) { return q.begin == at; });
        list.push_back(p);
        return strip;
    };
    const auto linked = [](const std::vector<pending_surface> &list, u32 at, u32 w, u32 h) {
        const auto q = std::find_if(list.rbegin(), list.rend(), [&](const pending_surface &p) { return p.begin == at; });
        return q != list.rend() && q->rects_n && rects_cover(*q, w, h);
    };
    {
        std::vector<pending_surface> list;
        resolve(list, AT, 1280, 704, 1280, 352);
        check(!linked(list, AT, 1280, 704), "strips: the first alone is not the surface");
        const strip_place second = resolve(list, AT + BAND, 1280, 704, 1280, 352);
        check(second.of == AT + 1 && !second.x && second.y == 352, "strips: one under the other");
        check(linked(list, AT, 1280, 704), "strips: both are the surface");
        auto over = list;
        resolve(over, AT + BAND + 0x40000, 640, 64, 640, 64);
        check(!linked(over, AT, 1280, 704), "strips: another resolve over the second alone");
        over = list;
        written_over(over, AT + BAND + 0x40000, AT + BAND + 0x41000);
        check(!linked(over, AT, 1280, 704), "strips: a write over the second alone");
        over = list;
        resolve(over, AT, 1280, 704, 1280, 352);
        check(linked(over, AT, 1280, 704), "strips: the first again, the second still there");
        resolve(over, AT + BAND + 0x40000, 640, 64, 640, 64);
        check(!linked(over, AT, 1280, 704), "strips: the first again, then another resolve over the second alone");
        over = list;
        resolve(over, AT + 2 * BAND, 640, 64, 640, 64);
        check(linked(over, AT, 1280, 704), "strips: another resolve behind the surface");
    }
    {
        // Side by side, three surfaces one behind the other (Far Cry 3's).
        std::vector<pending_surface> list;
        for (u32 n = 0; n < 3; ++n) resolve(list, AT + n * 2 * BAND, 1280, 704, 864, 704);
        for (u32 n = 0; n < 3; ++n) {
            const strip_place second = resolve(list, AT + n * 2 * BAND + 27 * 4096, 1280, 704, 416, 704, n == 2);
            check(second.of == AT + n * 2 * BAND + 1 && second.x == 864 && !second.y, "strips: side by side");
        }
        for (u32 n = 0; n < 3; ++n) check(linked(list, AT + n * 2 * BAND, 1280, 704), "strips: each surface behind the other");
        resolve(list, AT + 6 * BAND, 640, 352, 640, 352);
        check(linked(list, AT + 4 * BAND, 1280, 704), "strips: another resolve in the rest of the last one's band");
        check(!resolve(list, AT + 27 * 4096, 1312, 704, 416, 704).of, "strips: another pitch");
        check(!linked(list, AT, 1280, 704), "strips: another pitch over the second alone");
    }
}

} // namespace

int main() {
    strip_tests();
    XBOX360::XENOS::core cp;
    cp.reset();
    cp.port.ram = ram.data();
    cp.port.ram_size = ram.size();

    // The kernel's ring set-up (its values as the CPU wrote them).
    check(mmio(cp, REG::CP_RB_CNTL, 0x80000000u) && mmio(cp, REG::CP_RB_RPTR_WR, 0) && mmio(cp, REG::CP_RB_WPTR, 0), "the pointers reset");
    check(mmio(cp, REG::CP_RB_CNTL, 0x0002000c) && mmio(cp, REG::CP_RB_BASE, RING) && mmio(cp, REG::CP_RB_RPTR_ADDR, RPTR_AT | 2),
          "the ring and its writeback set");
    check(mmio(cp, REG::CP_ME_CNTL, 0x0000ffff), "the micro-engine released");

    // Register writes, scratch writeback, a memory write and an indirect buffer.
    u32 n = 0;
    auto ring = [&](u32 v) { put(RING + 4 * n++, v); };
    ring(type0(REG::SCRATCH_ADDR, 1)); ring(SCRATCH);
    ring(type0(REG::SCRATCH_UMSK, 1)); ring(0x4);
    ring(type0(REG::SCRATCH_REG0 + 2, 1)); ring(0x12345678);
    ring(type3(0x3d, 3)); ring(0x4000 | 2); ring(0xcafef00d); ring(0x0badbeef); // MEM_WRITE, 8-in-32
    put(IB, type0(0x2000, 2)); put(IB + 4, 7); put(IB + 8, 9);
    ring(type3(0x3f, 2)); ring(IB); ring(3);                                     // INDIRECT_BUFFER
    ring(type0(REG::COHER_STATUS_HOST, 1)); ring(0x83000000u);
    check(mmio(cp, REG::CP_RB_WPTR, n), "the ring runs");
    check(get(SCRATCH + 8) == 0x12345678, "scratch register 2 written back");
    check(get(0x4000) == 0xcafef00d && get(0x4004) == 0x0badbeef, "MEM_WRITE writes big-endian with mode 2");
    check(cp.file[0x2000] == 7 && cp.file[0x2001] == 9, "the indirect buffer's registers written");
    check(!(cp.file[REG::COHER_STATUS_HOST] & 0x80000000u), "the coherency request done at once");
    check(mmio_read(cp, REG::CP_RB_RPTR) == n && get(RPTR_AT) == n, "the read pointer at the write pointer, and written back");
    check(cp.idle(), "idle");

    // A WAIT_REG_MEM on memory holds the ring until the word changes.
    put(0x5000, 0);
    ring(type3(0x3c, 5)); ring(0x13); ring(0x5000 | 2); ring(1); ring(0xffffffffu); ring(0x10); // memory == 1
    ring(type0(0x2002, 1)); ring(5);
    check(mmio(cp, REG::CP_RB_WPTR, n), "the wait written");
    check(!cp.idle() && cp.file[0x2002] == 0, "the ring held at the wait");
    check(cp.retry(why, sizeof why) && !cp.idle(), "still held while memory differs");
    put(0x5000, 1);
    check(cp.retry(why, sizeof why) && cp.idle() && cp.file[0x2002] == 5, "the wait passes once memory matches");

    // A WAIT_REG_MEM inside an indirect buffer holds the buffer; the ring goes on after it, and the
    // buffer's rest runs first once memory matches.
    put(0x5000, 0);
    put(IB + 0x100, type3(0x3c, 5)); put(IB + 0x104, 0x13); put(IB + 0x108, 0x5000 | 2); put(IB + 0x10c, 2);
    put(IB + 0x110, 0xffffffffu); put(IB + 0x114, 0x10);
    put(IB + 0x118, type0(0x2003, 1)); put(IB + 0x11c, 6);
    ring(type3(0x3f, 2)); ring(IB + 0x100); ring(8);
    ring(type0(0x2004, 1)); ring(7);
    check(mmio(cp, REG::CP_RB_WPTR, n), "the buffer's wait written");
    check(!cp.idle() && cp.file[0x2003] == 0 && cp.file[0x2004] == 0, "the buffer held at its wait, the ring too");
    put(0x5000, 2);
    check(cp.retry(why, sizeof why) && cp.idle() && cp.file[0x2003] == 6 && cp.file[0x2004] == 7,
          "the buffer's rest, then the ring's, once memory matches");

    // Occlusion queries with a renderer still at work (its jobs finished up to `gpu_done`). Direct3D marks a query's end
    // block (0xFFFFFEED) by MEM_WRITE, then has the GPU write its counts there: the mark must be in RAM before them, however
    // late the CP's writes are made. After them, the query reads unfinished for ever and the game waits on it.
    {
        static u64 jobs = 0, gpu_done = 0;
        auto &r = cp.renderer;
        r.flush = [](void *, XBOX360::XENOS::command_list &commands) { commands.clear(); return ++jobs; };
        r.finished = [](void *, u64 job) { return job <= gpu_done; };
        r.settle = [](void *, u64, u8 *, u64, char *, size_t) { gpu_done = jobs; return true; };
        r.counts_samples = true;
        cp.async_resolves = true;
        constexpr u32 BEGIN = 0x6000, END = 0x6020, MARK = 0xfffffeedu, FENCE = 0x6100;
        const auto query = [&](u32 block) { ring(type0(0x2325, 1)); ring(block | 2); ring(type3(0x5b, 1)); ring(0x15); };
        const auto write = [&](u32 at, u32 v) { ring(type3(0x3d, 2)); ring(at | 2); ring(v); };
        query(BEGIN);
        write(FENCE, 1); // after the first query's counts: waits for them
        write(END + 16, MARK);
        query(END);
        write(FENCE + 4, 1);
        check(mmio(cp, REG::CP_RB_WPTR, n), "two queries in the ring");
        check(get(FENCE) == 0, "a fence waits for the query before it");
        check(get(END + 16) == MARK, "a query's mark is in RAM before the GPU may write its counts");
        put(END + 16, 123); // the GPU's count
        gpu_done = jobs;
        check(cp.retry(why, sizeof why), "the GPU done");
        check(get(FENCE) == 1 && get(FENCE + 4) == 1, "the fences written once it is");
        check(get(END + 16) == 123, "and nothing written over the count");
        // Words made leave the list of those to come: a poll of one the CPU has changed since reads RAM.
        query(BEGIN);
        write(FENCE, 5);
        check(mmio(cp, REG::CP_RB_WPTR, n), "a fence behind a query");
        gpu_done = jobs;
        check(cp.retry(why, sizeof why) && get(FENCE) == 5, "written");
        put(FENCE, 0);
        ring(type3(0x3c, 5)); ring(0x13); ring(FENCE | 2); ring(5); ring(0xffffffffu); ring(0x10);
        ring(type0(0x2005, 1)); ring(1);
        check(mmio(cp, REG::CP_RB_WPTR, n) && !cp.idle() && cp.file[0x2005] == 0, "a wait on a word the CPU took back holds");
        put(FENCE, 5);
        check(cp.retry(why, sizeof why) && cp.idle() && cp.file[0x2005] == 1, "until it is there again");
        cp.async_resolves = false;
    }

    // An opcode with no model stops the machine.
    ring(type3(0x7e, 1)); ring(1); // no such packet (VIZ_QUERY, 23h, had stood here until it was modelled)
    bool handled = false;
    u32 w = n;
    check(!cp.mmio(REG::CP_RB_WPTR, true, w, handled, why, sizeof why), "an unmodelled packet stops");

    if (failures) {
        std::printf("%d failure(s)\n", failures);
        return 1;
    }
    std::printf("xbox360 Xenos CP: all passed\n");
    return 0;
}
