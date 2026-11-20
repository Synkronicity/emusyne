#include "component/misc/kbc8042/kbc8042.h"

#include <cstdio>

namespace {
bool expect(bool condition, const char *what) {
    if (!condition) std::fprintf(stderr, "KBC8042 BX6: %s\n", what);
    return condition;
}
}

int main() {
    KBC8042::core kbc;
    kbc.reset();

    // Award BX6's POST05 sequence: controller self-test, disable auxiliary,
    // identify PS/2 mode, inject a keyboard byte, then enable scanning.
    kbc.write_command(0xaa);
    if (!expect((kbc.status() & 1) && kbc.read_data() == 0x55,
                "self-test should return 55h")) return 1;
    if (!expect(kbc.power_on_bat_pending,
                "controller self-test must not cancel keyboard power-on BAT")) return 1;
    kbc.write_command(0xa7);
    if (!expect((kbc.ccb & 0x20) != 0, "A7h should inhibit auxiliary port")) return 1;
    kbc.write_command(0xca);
    if (!expect((kbc.status() & 1) && (kbc.read_data() & 1),
                "CAh should report the PS/2 interface")) return 1;

    kbc.write_command(0xd2);
    kbc.write_data(0xaa);
    if (!expect(kbc.pump(), "D2h keyboard byte should request IRQ1")) return 1;
    if (!expect((kbc.status() & 0x21) == 1 && kbc.read_data() == 0xaa,
                "D2h should deliver an unmarked keyboard output byte")) return 1;
    kbc.write_data(0xf4);
    if (!expect(kbc.pump() && kbc.read_data() == 0xfa,
                "keyboard F4h should still return ACK")) return 1;

    // CA/CB is a mode register, not the command byte; writing it must not
    // silently alter IRQ enable or auxiliary disable state.
    const u8 old_ccb = kbc.ccb;
    kbc.write_command(0xcb);
    kbc.write_data(0x00);
    kbc.write_command(0xca);
    if (!expect(kbc.read_data() == 0x00 && kbc.ccb == old_ccb,
                "CBh should update only the controller mode")) return 1;
    kbc.reset();
    kbc.write_command(0xca);
    if (!expect(kbc.read_data() == 1, "power-on mode should be PS/2")) return 1;

    // Injected bytes remain readable while keyboard IRQs are disabled.
    kbc.write_command(0x60);
    kbc.write_data(static_cast<u8>(kbc.ccb & ~1u));
    kbc.write_command(0xd2);
    kbc.write_data(0x5a);
    if (!expect(!kbc.pump() && (kbc.status() & 1) && kbc.read_data() == 0x5a,
                "D2h delivery must respect the command-byte IRQ gate")) return 1;

    // A keyboard-device reset supersedes a still-scheduled power-on BAT.
    kbc.reset();
    kbc.write_data(0xff);
    if (!expect(kbc.pump() && kbc.read_data() == 0xfa,
                "keyboard FFh should acknowledge reset")) return 1;
    if (!expect(kbc.pump() && kbc.read_data() == 0xaa,
                "keyboard FFh should deliver its own BAT")) return 1;
    if (!expect(!kbc.deliver_power_on_bat() && !kbc.pump(),
                "scheduled power-on BAT must not duplicate explicit-reset BAT")) return 1;

    kbc.reset();
    if (!expect(kbc.deliver_power_on_bat(), "power-on BAT event should enqueue once")) return 1;
    kbc.write_data(0xff); // event fired, but host has not pumped the queued byte
    if (!expect(kbc.pump() && kbc.read_data() == 0xfa &&
                kbc.pump() && kbc.read_data() == 0xaa && !kbc.pump(),
                "explicit reset should remove a still-queued unsolicited BAT")) return 1;

    // The cancelled power-on BAT occupied ring slot 0. Reuse every intervening
    // slot, then place an auxiliary byte in slot 0 while BAT cancellation is
    // still active. Its reused slot must no longer carry the old BAT tag.
    for (u32 i = 0; i < 61; ++i) {
        kbc.push_aux_reply(static_cast<u8>(i));
        kbc.pump();
        if (!expect((kbc.status() & 0x21) == 0x21 &&
                    kbc.read_data() == static_cast<u8>(i),
                    "auxiliary ring traversal should preserve bytes")) return 1;
    }
    kbc.push_aux_reply(0x5a); // q_tail wrapped to the old BAT slot
    kbc.pump();
    if (!expect((kbc.status() & 0x21) == 0x21 && kbc.read_data() == 0x5a,
                "recycled BAT slot must deliver an auxiliary byte")) return 1;

    kbc.reset();
    kbc.write_command(0xaa);
    if (!expect(kbc.read_data() == 0x55 && kbc.deliver_power_on_bat() &&
                !kbc.deliver_power_on_bat() && kbc.pump() && kbc.read_data() == 0xaa,
                "unreset keyboard should announce power-on BAT exactly once")) return 1;
    return 0;
}
