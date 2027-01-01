// Profiles for the players who have none. A game with split screen (Hydro Thunder Hurricane) wants each player signed in to a
// profile, and the console makes one only by hand: a name typed with a controller, for each player. Where more controllers are
// connected than the hard drive has profiles, the missing ones are made as a title starts (the guest patch "profiles for more
// players", xbox360_patches.cpp), by XAM's own code, so that they are what the console would have made: offline profiles named
// Player2 and on, in the sign-in list from then on. With one controller and one profile nothing is ever written.
#include <array>
#include <cstdio>
#include <vector>

#include "helpers/fatx/xbox360_content.h"
#include "helpers/ram_write_log.h"
#include "usb/xbox360_controller.h"
#include "xbox360_bus.h"
#include "xbox360_patches.h"

namespace XBOX360 {

bool core::put_guest(PPC::core &c, u64 at, std::span<const u8> bytes) {
    for (size_t i = 0; i < bytes.size(); ++i) {
        const translation t = translate(c.next_address(at + i), access::write);
        if (t.what != translation::kind::ram || t.physical >= RAM_SIZE) return false;
        ram[t.physical] = bytes[i];
        jsm::g_ram_write_log.note(ram + t.physical, 1);
    }
    return true;
}

// XamNotifyCreateListener's call (thread c), and each return to it from XAM's code that writes a profile, which is called from a
// frame of this call's own with the account in it; once every player has one, the listener's own code runs.
bool core::make_profiles_call(PPC::core &c, u64 &cycles) {
    // stwu r1,-0x220(r1): the frame, the account from +0x60 (what lies below is the call's own).
    static constexpr u32 PUSH_FRAME = 0x9421fde0, FRAME = 0x220, ACCOUNT = 0x60;
    // The account as XamProfileCreate takes it (380 bytes): flags, the name (16 letters of 16 bits) from +8, then all that only
    // a Live account has.
    static constexpr size_t ACCOUNT_BYTES = 0x17c, NAME = 8;
    static constexpr u32 HARD_DRIVE = 1, NEW = 1;
    cycles = 0;
    auto &r = c.regs;
    const u64 here = c.cia;
    // The next profile to make: one for each controller past the profiles there are, by the first player's number that is free; 0: none.
    const auto missing = [&]() -> u64 {
        size_t players = 0;
        for (const auto &port : controller_ports) players += port.plugged != nullptr;
        if (players < 2) return 0;
        const std::vector<u64> there = drive_profiles();
        if (there.size() >= players) return 0;
        for (u64 n = there.empty() ? 1 : 2; n <= 4; ++n)
            if (const u64 xuid = xbox360_content::PLAYER_PROFILE + n; std::ranges::find(there, xuid) == there.end()) return xuid;
        return 0;
    };
    const auto make = [&](u64 xuid) {
        std::array<u8, ACCOUNT_BYTES> account{};
        const char name[] = {'P', 'l', 'a', 'y', 'e', 'r', static_cast<char>('0' + (xuid & 15))};
        for (size_t i = 0; i < sizeof name; ++i) account[NAME + 2 * i + 1] = static_cast<u8>(name[i]);
        if (!put_guest(c, r.gpr[1] + ACCOUNT, account)) return false;
        make_profiles_now = make_profiles_step::making, make_profiles_xuid = xuid;
        r.gpr[3] = HARD_DRIVE, r.gpr[4] = xuid, r.gpr[5] = r.gpr[1] + ACCOUNT, r.gpr[6] = NEW;
        r.lr = here;
        r.pc = c.next_address(here + (static_cast<i64>(XAM_WRITE_NEW_PROFILE) - static_cast<i64>(XAM_NOTIFY_CREATE_LISTENER)));
        return true;
    };
    const auto leave = [&] {
        r.gpr[1] += FRAME;
        r.gpr[3] = make_profiles_args[0], r.gpr[4] = make_profiles_args[1];
        r.lr = make_profiles_lr;
    };
    if (make_profiles_now == make_profiles_step::waiting && &cpu() == &c) {
        if (const u64 xuid = missing()) {
            // (The frame made by the guest's own instruction: start_title_call.)
            const u64 caller = r.gpr[1];
            PPC::decode(PUSH_FRAME)->exec(c, PUSH_FRAME);
            if (r.pc != c.next_address(here + 4)) return true;
            make_profiles_sp = r.gpr[1], make_profiles_lr = r.lr;
            make_profiles_args[0] = r.gpr[3], make_profiles_args[1] = r.gpr[4];
            if (make(xuid)) return true;
            r.gpr[1] = caller;
            make_profiles_now = make_profiles_step::failed;
            std::fprintf(stderr, "[xbox360] no profile made for player %u: no room for its account on the title's stack\n", static_cast<u32>(xuid & 15));
        }
    } else if (make_profiles_now == make_profiles_step::making && r.gpr[1] == make_profiles_sp) {
        const u32 result = static_cast<u32>(r.gpr[3]), player = static_cast<u32>(make_profiles_xuid & 15);
        if (static_cast<i32>(result) < 0) {
            std::fprintf(stderr, "[xbox360] no profile made for player %u: XAM answered %08x\n", player, result);
            make_profiles_now = make_profiles_step::failed; // (not asked again till the next power-on)
        } else {
            std::fprintf(stderr, "[xbox360] a profile for player %u made on the hard drive: Player%u\n", player, player);
            const u64 made = make_profiles_xuid, next = missing();
            if (next && next != made && make(next)) return true;
            make_profiles_now = next == made ? make_profiles_step::failed : make_profiles_step::waiting;
        }
        leave();
    }
    PPC::decode(HOST_CALL_DISPLACED)->exec(c, HOST_CALL_DISPLACED);
    return true;
}

} // namespace XBOX360
