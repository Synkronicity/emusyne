#include "component/misc/sst29ee010/sst29ee010.h"

#include <cstdio>
#include <cstdlib>
#include <vector>

namespace {
void require(bool ok, const char *why) {
    if (!ok) { std::fprintf(stderr, "sst29ee010: %s\n", why); std::exit(1); }
}

struct fixture {
    std::vector<u8> array = std::vector<u8>(SST29EE010::core::SIZE);
    SST29EE010::core chip{};
    u64 now{1000};
    u32 programmed_offset{~0u}, programmed_size{}, programs{};

    fixture() {
        for (u32 i = 0; i < array.size(); ++i) array[i] = static_cast<u8>(i * 13 + 5);
        chip.array = array.data();
        chip.owner = this;
        chip.programmed = [](void *p, u32 offset, u32 size) {
            auto &f = *static_cast<fixture *>(p);
            f.programmed_offset = offset;
            f.programmed_size = size;
            f.programs++;
        };
    }
    void write(u32 offset, u8 value) { chip.write(offset, value, now); now += 1000; }
    u8 read(u32 offset) { const u8 value = chip.read(offset, now); now += 1000; return value; }
    void sequence(u8 last) { write(0x5555, 0xaa); write(0x2aaa, 0x55); write(0x5555, last); }
    void six_byte(u8 last) { sequence(0x80); sequence(last); }
    void time_out() { now += SST29EE010::core::BYTE_LOAD_TIMEOUT_NS; }
};

void software_id() {
    fixture f;
    require(f.read(0) == f.array[0] && f.read(1) == f.array[1], "reads start on the array");
    f.sequence(0x90);
    require(f.read(0) == 0xbf && f.read(1) == 0x07, "AA/55/90 reads back SST and the 29EE010");
    f.sequence(0xf0);
    require(f.read(0) == f.array[0], "AA/55/F0 returns to the array");
    f.six_byte(0x60);
    require(f.read(0x10000) == 0xbf && f.read(0x10001) == 0x07, "the six-byte entry, IDs on A0");
    f.write(0x1234, 0xf0);
    require(f.read(1) == f.array[1], "a lone F0 leaves Software ID mode");
    // Commands decode A14-A0 only: the same entry through the top half of the part.
    f.write(0x15555, 0xaa); f.write(0x1aaaa, 0x55); f.write(0x1d555, 0x90);
    require(f.read(0) == 0xbf, "A16-A15 are don't care for command addresses");
    f.chip.reset();
    require(f.read(0) == f.array[0], "power-on reads the array");
}

void page_write() {
    fixture f;
    const std::vector<u8> before = f.array;
    f.write(0x1a010, 0x12);
    f.time_out();
    require(f.read(0x1a010) == before[0x1a010] && !f.programs, "protection drops a bare write");

    f.sequence(0xa0);
    for (u32 i = 0; i < 64; ++i) f.write(0x1a000 + i, static_cast<u8>(0x80 + i));
    const u8 poll = f.read(0x1a03f), again = f.read(0x1a03f);
    require((poll & 0x80) == (~0xbfu & 0x80) && ((poll ^ again) & 0x40), "busy reads poll and toggle");
    f.time_out();
    require(f.read(0x1a000) == 0x80 && f.read(0x1a03f) == 0xbf, "the loaded bytes are programmed");
    require(f.read(0x1a040) == 0xff && f.read(0x1a07f) == 0xff, "the bytes not loaded are erased");
    require(f.read(0x1a080) == before[0x1a080], "the next page is untouched");
    require(f.programs == 1 && f.programmed_offset == 0x1a000 && f.programmed_size == 128,
            "the board hears which page changed");

    // A write to another page ends the load at once; without its own sequence it is dropped.
    f.sequence(0xa0);
    f.write(0x1a100, 0x55);
    f.write(0x1a180, 0x66);
    require(f.programs == 2 && f.programmed_offset == 0x1a100, "another page commits the load");
    require(f.read(0x1a100) == 0x55 && f.read(0x1a180) == before[0x1a180],
            "an unsequenced write stays dropped under protection");
}

void protection_and_erase() {
    fixture f;
    f.six_byte(0x20);
    require(!f.chip.data_protection, "AA/55/80/AA/55/20 unprotects");
    f.write(0x200, 0x42);
    f.time_out();
    require(f.read(0x200) == 0x42 && f.read(0x201) == 0xff, "an unprotected write loads a page");
    f.sequence(0xa0);
    f.write(0x300, 0x43);
    f.time_out();
    require(f.chip.data_protection && f.read(0x300) == 0x43, "a protected write protects again");
    f.write(0x400, 0x44);
    f.time_out();
    require(f.read(0x400) != 0x44, "and stray writes are dropped again");

    f.sequence(0xa0);
    f.write(0x500, 0x45);
    f.chip.reset();
    require(f.read(0x500) == 0x45 && f.chip.data_protection, "reset finishes a load; protection stays");

    f.six_byte(0x10);
    bool erased = true;
    for (u32 i = 0; i < SST29EE010::core::SIZE; ++i) erased = erased && f.array[i] == 0xff;
    require(erased && f.programmed_offset == 0 && f.programmed_size == SST29EE010::core::SIZE,
            "chip erase clears the whole array");
}
} // namespace

int main() {
    software_id();
    page_write();
    protection_and_erase();
    std::puts("sst29ee010: ok");
    return 0;
}
