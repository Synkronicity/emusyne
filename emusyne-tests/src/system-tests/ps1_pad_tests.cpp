#include <array>
#include <cstdio>
#include <cstring>
#include <memory>

#include "system/ps1/peripheral/ps1_digital_pad.h"
#include "helpers/serialize/serialize.h"
#include "system/ps1/ps1_bus.h"

// The PlayStation pad's two button bytes, each host button held alone and in the pairs a direction pad gives, against the
// order on the wire (0: held): Select, L3, R3, Start, Up, Right, Down, Left; L2, R2, L1, R1, Triangle, Circle, Cross, Square.
// The main volume's registers, which hold half the volume. And a save state loaded by another console than made it, as after a restart
// of the program: what it knows of its surroundings stays its own.
namespace {
int failures = 0;
void require(bool valid, const char *what, unsigned got, unsigned wanted) {
    if (valid) return;
    std::fprintf(stderr, "ps1-pad: %s: %04x, not %04x\n", what, got, wanted);
    ++failures;
}
} // namespace

int main() {
    const auto console = std::make_unique<PS1::core>();
    physical_io_device pio;
    PS1::SIO::initialize_gamepad_pio(pio, 1, "pad");
    pio.connected = true;
    PS1::SIO::digital_gamepad pad;
    pad.pio = &pio;
    if (!pad.attach(console.get())) {
        std::fputs("ps1-pad: the pad found not all of its buttons\n", stderr);
        return 1;
    }
    const auto wire = [&](std::initializer_list<u32> held) {
        for (HID_digital_button &b : pio.controller.digital_buttons) {
            b.state = 0;
            for (const u32 id : held) b.state |= b.common_id == static_cast<JKEYS>(id);
        }
        pad.latch_buttons();
        return static_cast<unsigned>(static_cast<u16>(~(pad.buttons[0] | pad.buttons[1] << 8)));
    };
    static const struct { const char *name; u32 id; unsigned bit; } buttons[] = {
        {"select", DBCID_co_select, 0}, {"start", DBCID_co_start, 3}, {"up", DBCID_co_up, 4}, {"right", DBCID_co_right, 5},
        {"down", DBCID_co_down, 6}, {"left", DBCID_co_left, 7}, {"L2", DBCID_co_shoulder_left2, 8}, {"R2", DBCID_co_shoulder_right2, 9},
        {"L1", DBCID_co_shoulder_left, 10}, {"R1", DBCID_co_shoulder_right, 11}, {"triangle", DBCID_co_fire4, 12},
        {"circle", DBCID_co_fire5, 13}, {"cross", DBCID_co_fire2, 14}, {"square", DBCID_co_fire1, 15}};
    require(wire({}) == 0, "nothing held", wire({}), 0);
    for (const auto &a : buttons) {
        const unsigned got = wire({a.id});
        require(got == 1u << a.bit, a.name, got, 1u << a.bit);
        for (const auto &b : buttons) {
            const unsigned both = wire({a.id, b.id}), wanted = 1u << a.bit | 1u << b.bit;
            require(both == wanted, a.name, both, wanted);
        }
    }
    pad.detach();

    // Main volume: 3FFFh is full, 4000h full and inverted; the current volume reads back whole.
    static const struct { u16 written, current; } volumes[] = {{0x3fff, 0x7ffe}, {0x2000, 0x4000}, {0, 0}, {0x4000, 0x8000}};
    for (const auto &v : volumes)
        for (u32 side = 0; side < 4; side += 2) {
            console->spu.mainbus_write(0x1F801D80 + side, 2, v.written);
            const u32 held = console->spu.mainbus_read(0x1F801D80 + side, 2) & 0xffff, now = console->spu.mainbus_read(0x1F801DB8 + side, 2) & 0xffff;
            require(held == v.written, "main volume as written", held, v.written);
            require(now == v.current, "current main volume", now, v.current);
        }
    const auto maker = std::make_unique<PS1::core>(), other = std::make_unique<PS1::core>();
    for (PS1::core *const one : {maker.get(), other.get()}) {
        one->describe_io();
        one->reset();
    }
    const auto pages = std::make_unique<std::array<u8, sizeof(other->mem.pages) + sizeof(other->mem.iopages)>>();
    std::memcpy(pages->data(), other->mem.pages, sizeof other->mem.pages);
    std::memcpy(pages->data() + sizeof other->mem.pages, other->mem.iopages, sizeof other->mem.iopages);
    maker->mem.MRAM[0x1234] = 0x5a;
    serialized_state state;
    maker->save_state(state);
    deserialize_ret loaded{};
    other->load_state(state, loaded);
    if (loaded.reason[0]) std::fprintf(stderr, "ps1-pad: %s\n", loaded.reason);
    require(loaded.success == 1, "a state of this version loads", loaded.success, 1);
    require(other->mem.MRAM[0x1234] == 0x5a, "the state's RAM", other->mem.MRAM[0x1234], 0x5a);
    require(!std::memcmp(pages->data(), other->mem.pages, sizeof other->mem.pages) &&
                !std::memcmp(pages->data() + sizeof other->mem.pages, other->mem.iopages, sizeof other->mem.iopages),
            "its own memory handlers", 0, 1);
    bool own = other->spu.bus == other.get() && other->gpu.bus == other.get() && other->cdrom.bus == other.get() && other->mdec.bus == other.get() &&
               other->dma.bus == other.get() && other->sio0.bus == other.get();
    for (const auto &v : other->spu.voices) own = own && v.bus != maker.get();
    for (const auto &c : other->dma.channels) own = own && c.bus == other.get();
    for (const auto &t : other->timers) own = own && t.bus != maker.get();
    require(own, "its parts still belong to it", own, 1);
    for (auto &section : state.sections) section.version = 1;
    loaded = {};
    other->load_state(state, loaded);
    require(loaded.success == 0 && loaded.reason[0], "an older version is refused with a reason", loaded.success, 0);
    if (failures) return 1;
    std::puts("ps1-pad: pass");
}
