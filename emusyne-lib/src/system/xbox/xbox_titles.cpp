#include "xbox_titles.h"
#include "xbox_bus.h"
#include "component/cpu/x86/host_mmu/ram_watch.h"
#include "helpers/sha1.h"
#include "helpers/test_env.h"
#include "helpers/xbe_patch.h"
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace XBOX {
namespace {
constexpr u64 sector_bytes = 2048, descriptor_offset = 32 * sector_bytes;
u32 le32(const u8 *p) { return static_cast<u32>(p[0]) | static_cast<u32>(p[1]) << 8 | static_cast<u32>(p[2]) << 16 | static_cast<u32>(p[3]) << 24; }
u16 le16(const u8 *p) { return static_cast<u16>(p[0] | p[1] << 8); }

// Half-Life 2, USA, Europe, loads its first map with the control word at 037Fh, extended, and its
// collision code's closest-point search works in doubles; at FP32 it meets a feature pair it cannot
// have and stops the console with its own fatal error, KeBugCheck 1Eh.
// Big Mutha Truckers, USA; title 454D0002, version 1, reads its archive through a queue whose
// "next to issue", c8f60 kind 1, returns the slot last allocated, its hint, without checking the
// slot is filled. The allocator publishes the hint before it returns; one caller, c9390, allocates
// the slot's buffer, a whole malloc, before filling it; both callers store the slot's state before
// the rest. The pump thread running in that window issues the slot as it stands: a released slot's
// last request into buffer 0, a DMA to physical 0 that stops the console, bug check 0Ah, or a fresh
// slot's offset of FFFFFFFFh, read past the disc's end for ever. Its other queue, c9a40, checks the
// hinted slot's state. The fix: the pump always looks for a queued slot, c8ff6, and both callers
// store the state last, c934e, c943e, the same instructions reordered.
constexpr u8 bmt_scan_was[] = {0x73, 0x19}, bmt_scan_now[] = {0xeb, 0x19};
constexpr u8 bmt_fill_was[] = {
    0xc6, 0x40, 0x30, 0x00, 0xc7, 0x40, 0x14, 0x01, 0x00, 0x00, 0x00, 0x89, 0x18, 0x89, 0x68,
    0x04, 0x89, 0x78, 0x08, 0x89, 0x70, 0x0c, 0xc6, 0x40, 0x31, 0x00, 0x8b, 0x56, 0x18, 0x8b,
    0x4e, 0x14, 0xc7, 0x40, 0x18, 0x00, 0x00, 0x00, 0x00, 0x03, 0xca, 0x89, 0x48, 0x10};
constexpr u8 bmt_fill_now[] = {
    0xc6, 0x40, 0x30, 0x00, 0x89, 0x18, 0x89, 0x68, 0x04, 0x89, 0x78, 0x08, 0x89, 0x70, 0x0c,
    0xc6, 0x40, 0x31, 0x00, 0x8b, 0x56, 0x18, 0x8b, 0x4e, 0x14, 0xc7, 0x40, 0x18, 0x00, 0x00,
    0x00, 0x00, 0x03, 0xca, 0x89, 0x48, 0x10, 0xc7, 0x40, 0x14, 0x01, 0x00, 0x00, 0x00};
constexpr u8 bmt_buffer_fill_was[] = {
    0xb8, 0x01, 0x00, 0x00, 0x00, 0x88, 0x47, 0x30, 0x89, 0x47, 0x14, 0x89, 0x6f, 0x04, 0x89,
    0x77, 0x08, 0xc6, 0x47, 0x31, 0x00, 0x89, 0x5f, 0x0c, 0x8b, 0x43, 0x18, 0x8b, 0x53, 0x14,
    0x03, 0xd0, 0x89, 0x57, 0x10, 0x8b, 0x43, 0x20, 0x03, 0xc6, 0x89, 0x43, 0x20};
constexpr u8 bmt_buffer_fill_now[] = {
    0x8b, 0x43, 0x18, 0x8b, 0x53, 0x14, 0x03, 0xd0, 0x89, 0x57, 0x10, 0x89, 0x6f, 0x04, 0x89,
    0x77, 0x08, 0xc6, 0x47, 0x31, 0x00, 0x89, 0x5f, 0x0c, 0x8b, 0x43, 0x20, 0x03, 0xc6, 0x89,
    0x43, 0x20, 0xb8, 0x01, 0x00, 0x00, 0x00, 0x88, 0x47, 0x30, 0x89, 0x47, 0x14};
constexpr code_site bmt_sites[] = {
    {0xc8ff6, bmt_scan_was, bmt_scan_now},
    {0xc934e, bmt_fill_was, bmt_fill_now},
    {0xc943e, bmt_buffer_fill_was, bmt_buffer_fill_now},
};
constexpr title_fix bmt_fixes[] = {{"the archive queue issues slots before they are filled", bmt_sites}};
static_assert(sizeof bmt_fill_was == sizeof bmt_fill_now && sizeof bmt_buffer_fill_was == sizeof bmt_buffer_fill_now);

// Driver: Parallel Lines, USA and Europe; title 4947007F. Its main loop, 1DBBD0 to the back branch at 1DBD44, reads
// the performance counter, advances its scheduler by the ticks since its last pass, calls its frame and goes round again
// at once: it never waits, and takes all of the CPU's time. The back branch now goes through 0F FF 01 and a HLT in the
// padding after the function, 1DBD51, a HLT that wakes after the next device event: the loop looks again after anything
// that could change what it reads, its scheduler adding the same ticks in fewer passes.
constexpr u8 driver_back_was[] = {0x0f, 0x84, 0x86, 0xfe, 0xff, 0xff}, driver_back_now[] = {0x0f, 0x84, 0x07, 0x00, 0x00, 0x00};
constexpr u8 driver_park_was[] = {0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc},
             driver_park_now[] = {0x0f, 0xff, 0x01, 0xf4, 0xe9, 0x76, 0xfe, 0xff, 0xff};
constexpr code_site driver_sites[] = {
    {0x1dbd44, driver_back_was, driver_back_now},
    {0x1dbd51, driver_park_was, driver_park_now},
};
constexpr title_fix driver_fixes[] = {{"its main loop waits for the next event", driver_sites}};

// Dark Summit, USA; title 54510004. After each picture its main loop, 60310 to the back branch at 60358, asks Direct3D
// whether the GPU is still at work (15C430) and does its small jobs, its sound among them, over and over until the picture
// is shown: it never waits, and takes all of the CPU's time (issue 78). The back branch now goes to 0F FF 01 and a HLT in the
// six bytes of padding before the loop's head, 6030A, a HLT that wakes after the next device event.
constexpr u8 summit_pad_was[] = {0x8d, 0x9b, 0x00, 0x00, 0x00, 0x00}, summit_pad_now[] = {0x0f, 0xff, 0x01, 0xf4, 0x90, 0x90};
constexpr u8 summit_back_was[] = {0x85, 0xc0, 0x75, 0xb6}, summit_back_now[] = {0x85, 0xc0, 0x75, 0xb0};
constexpr code_site summit_sites[] = {{0x6030a, summit_pad_was, summit_pad_now}, {0x60356, summit_back_was, summit_back_now}};
constexpr title_fix summit_fixes[] = {{"its wait for the GPU sleeps until the next event", summit_sites}};

// NASCAR Heat 2002, USA; title 49470009. While its other thread presents, its main one asks at 5E3B0 over and over whether
// the next step of the race is due, by the time stamp counter, setting the x87's precision twice each time: most of the CPU's
// time in every scene. Where none is due the function's branch now goes to the six bytes of padding behind it, 5E3EA: 0F FF 01
// and a HLT that wakes after the next device event, then the function's own end.
constexpr u8 nascar_due_was[] = {0x85, 0xc0, 0x7e, 0x0f}, nascar_due_now[] = {0x85, 0xc0, 0x7e, 0x11};
constexpr u8 nascar_pad_was[] = {0x90, 0x90, 0x90, 0x90, 0x90, 0x90}, nascar_pad_now[] = {0x0f, 0xff, 0x01, 0xf4, 0x5e, 0xc3};
constexpr code_site nascar_sites[] = {{0x5e3ea, nascar_pad_was, nascar_pad_now}, {0x5e3d5, nascar_due_was, nascar_due_now}};
constexpr title_fix nascar_fixes[] = {{"its wait for the race's next step sleeps until the next event", nascar_sites}};

// DreamWorks Over the Hedge, USA and Europe; title 41560058. Direct3D's vblank handler, 214A20, shows a flip only in the
// vblank its count (21E278) equals the flip's target, and Reset, 210C20, adds one to that count when its parity matches
// the encoder's field. On the console the handler takes every vblank and the two never drift apart; a vblank the CPU
// did not take leaves them apart, and a flip due as Reset adds its one is never shown: the GPU waits at FLIP_STALL and
// the title on its semaphore for good. The compare, 214A62, now shows a flip whose vblank has come or passed.
constexpr u8 hedge_flip_was[] = {0x3b, 0xfa, 0x75, 0x7f}, hedge_flip_now[] = {0x3b, 0xfa, 0x7c, 0x7f};
constexpr code_site hedge_sites[] = {{0x214a62, hedge_flip_was, hedge_flip_now}};
constexpr title_fix hedge_fixes[] = {{"a flip due as Reset moves the vblank count still shows", hedge_sites}};

// Knight's Apprentice: Memorick's Adventures, USA and Europe; title 4D490004. As the Floating Isles load, it copies a sound
// named o_portal_utilis + E9h + .wavxbox to the utility partition. Kernel 1.0.4627's FATX name check, 8002A8F0, reads
// each character with MOVSX and tests bit (c & 31) of the bitmap dword at 800124B4 + 4 * (c >> 5), so 80h-FFh test the
// four dwords before the bitmap, code addresses: E9h is refused (STATUS_OBJECT_NAME_INVALID), the copy and every open
// fail, and the title shows its dirty-disc message and retries for good, as a console with this kernel does. With MOVZX
// at 8002A92C the character is read unsigned: 80h-FFh test the four dwords after the bitmap, all zero, and are legal.
// A kernel with other bytes there is left as it is.
constexpr u8 knights_name_was[] = {0x0f, 0xbe, 0xd1}, knights_name_now[] = {0x0f, 0xb6, 0xd1};
constexpr code_site knights_sites[] = {{0x8002a92c, knights_name_was, knights_name_now}};
constexpr title_fix knights_fixes[] = {{"kernel 4627's FATX name check reads characters unsigned", knights_sites}};

// Xbox Music Mixer, USA; title 4D53005A. At its start and on each tray change it looks at the disc: one with a
// default.xbe is an Xbox game disc, and XAPI's check at 000D0284 must find it authentic or the title hands it to the
// dashboard (XLaunchNewImage with no image). The check reads the drive's authentication page (MODE SENSE 3Eh) for a
// disc authenticated in its Xbox partition, then the disc's security sector (READ DVD STRUCTURE, layer FEh), and
// verifies the sector's certificate timestamp, SHA-1 and RSA signature. A disc image has no security sector and the
// drive cannot authenticate it, so the title went back to the dashboard on every start. The check returns success
// here; its other caller, XAPI's start, ignores the result. So another game's disc put in while the title runs is
// taken as its own, not handed to the dashboard.
constexpr u8 music_mixer_check_was[] = {0x55, 0x8b, 0xec, 0x81, 0xec, 0xcc, 0x06, 0x00,
                                        0x00, 0xa1, 0x18, 0x01, 0x01, 0x00, 0x53, 0x33},
             music_mixer_check_now[] = {0x33, 0xc0, 0xc3, 0x81, 0xec, 0xcc, 0x06, 0x00,
                                        0x00, 0xa1, 0x18, 0x01, 0x01, 0x00, 0x53, 0x33};
constexpr code_site music_mixer_sites[] = {{0x000d0284, music_mixer_check_was, music_mixer_check_now}};
constexpr title_fix music_mixer_fixes[] = {{"its disc authenticity check passes", music_mixer_sites}};

// Dead or Alive Ultimate's two discs share a title ID and default.xbe, a loader: the widescreen is
// Dead or Alive 2 Ultimate's, the second disc's game, whose data is in DOA2/.
struct title_entry { u32 id; title_quirks quirks; };
constexpr title_entry titles[] = {
    {0x45410042, {.widescreen = true}}, // 007 Everything or Nothing
    {0x45410026, {.widescreen = true}}, // 007 Nightfire
    {0x55530036, {.widescreen = true}}, // 187 Ride or Die
    {0x4541000b, {.drive_timing = 2}}, // 2002 FIFA World Cup
    {0x45530018, {.widescreen = true}}, // 25 to Life
    {0x56550042, {.widescreen = true}}, // 50 Cent: Bulletproof
    {0x4d4a0009, {.widescreen = true}}, // Advent Rising
    {0x41430007, {.widescreen = true}}, // Aggressive Inline
    {0x5451000f, {.widescreen = true}}, // Alter Echo
    {0x4d530041, {.widescreen = true}}, // Amped 2
    {0x4d530005, {.widescreen = true}}, // Amped: Freestyle Snowboarding
    {0x4c41000d, {.widescreen = true}}, // Armed and Dangerous
    {0x49470079, {.widescreen = true}}, // Atari Anthology
    {0x4143000a, {.widescreen = true}}, // ATV Quad Power Racing 2
    {0x4d530007, {.widescreen = true}}, // Azurik: Rise of Perathia
    {0x4950000a, {.gpu_time = gpu_timing::slow}}, // Baldur's Gate: Dark Alliance II
    {0x45410389, {.widescreen = true}}, // Batman Begins
    {0x454d0002, {.fixes = bmt_fixes}}, // Big Mutha Truckers
    {0x45410083, {.widescreen = true}}, // Black
    {0x4d530065, {.exact_edges = true}}, // Blinx 2: Masters of Time & Space
    {0x5451001d, {.widescreen = true}}, // Broken Sword: The Sleeping Dragon
    {0x5553005a, {.widescreen = true}}, // Brothers in Arms: Earned in Blood
    {0x5553003c, {.widescreen = true}}, // Brothers in Arms: Road to Hill 30
    {0x5553005b, {.widescreen = true}}, // Brothers in Arms: Road to Hill 30
    {0x56550005, {.widescreen = true}}, // Buffy the Vampire Slayer: Chaos Bleeds
    {0x41430006, {.widescreen = true}}, // Burnout
    {0x41430019, {.widescreen = true}}, // Burnout 2: Point of Impact
    {0x4541005b, {.widescreen = true}}, // Burnout 3: Takedown
    {0x41560051, {.widescreen = true}}, // Call of Duty 2: Big Red One
    {0x4156005d, {.widescreen = true}}, // Call of Duty 3
    {0x4156002a, {.widescreen = true}}, // Call of Duty: Finest Hour
    {0x4541005c, {.widescreen = true}}, // Catwoman
    {0x56550026, {.widescreen = true, .flip_interval = 0x53bfe4}}, // The Chronicles of Riddick: Escape from Butcher Bay
    {0x5655003b, {.widescreen = true}}, // The Chronicles of Riddick: Escape from Butcher Bay
    {0x54540012, {.widescreen = true}}, // Close Combat: First to Fight
    {0x5553004b, {.widescreen = true}}, // Cold Fear
    {0x434d0010, {.widescreen = true}}, // Colin McRae Rally 04
    {0x434d002b, {.widescreen = true}}, // Colin McRae Rally 2005
    {0x53500001, {.widescreen = true}}, // Combat Elite: WWII Paratroopers
    {0x47560003, {.widescreen = true}}, // Combat: Task Force 121
    {0x45530008, {.widescreen = true}}, // Commandos 2
    {0x5343000a, {.widescreen = true}}, // Conflict: Vietnam
    {0x5655001f, {.widescreen = true}}, // Crash Nitro Kart
    {0x56550041, {.pictures_a_vblank = 4}}, // Crash Tag Team Racing
    {0x45530004, {.pictures_a_vblank = 4}}, // Thief: Deadly Shadows
    {0x4d57002d, {.pictures_a_vblank = 4}}, // Midway Arcade Treasures 3 (400 to 760 a vblank at three games' controls screens)
    {0x56550036, {.widescreen = true}}, // Crash Twinsanity
    {0x4b4e0019, {.widescreen = true}}, // Dance Dance Revolution Ultramix
    {0x4b4e0021, {.widescreen = true}}, // Dance Dance Revolution Ultramix 2
    {0x4b4e0029, {.widescreen = true}}, // Dance Dance Revolution Ultramix 3
    {0x54510004, {.fixes = summit_fixes, .halt_call = 0x6030a}}, // Dark Summit
    {0x49470009, {.fixes = nascar_fixes, .halt_call = 0x5e3ea}}, // NASCAR Heat 2002
    {0x4d53002d, {.widescreen = true}}, // Dead or Alive 3
    {0x54430001, {.widescreen = true}}, // Dead or Alive 3
    {0x54430006, {.widescreen_file = "DOA2/datadvd.afs"}}, // Dead or Alive Ultimate
    {0x54430007, {.widescreen = true}}, // Dead or Alive Xtreme Beach Volleyball
    {0x4541002c, {.widescreen = true}}, // Dead to Rights
    {0x4e4d0005, {.widescreen = true}}, // Dead to Rights
    {0x54510026, {.widescreen = true}}, // Destroy All Humans!
    {0x54510106, {.widescreen = true}}, // Destroy All Humans! 2
    {0x54510109, {.widescreen = true}}, // Disney/Pixar Ratatouille
    {0x41560020, {.widescreen = true, .x87_follows_control_word = true}}, // Doom 3
    {0x4156004e, {.widescreen = true, .x87_follows_control_word = true}}, // Doom 3: Resurrection of Evil
    {0x42550004, {.widescreen = true}}, // Double-S.T.E.A.L. - The Second Clash
    {0x55530012, {.widescreen = true}}, // Dragon's Lair 3D: Return to the Lair
    {0x41560058, {.fixes = hedge_fixes}}, // DreamWorks Over the Hedge
    {0x49470038, {.widescreen = true}}, // Driv3r
    {0x4947007f, {.widescreen = true, .fixes = driver_fixes, .halt_call = 0x1dbd51}}, // Driver: Parallel Lines
    {0x53570001, {.widescreen = true}}, // Enclave
    {0x5655000e, {.widescreen = true}}, // Enclave
    {0x53450031, {.widescreen = true}}, // ESPN NBA 2K5
    {0x53450080, {.widescreen = true}}, // ESPN NBA 2K5
    {0x53450023, {.widescreen = true}}, // ESPN NBA Basketball 2k4
    {0x5345002e, {.widescreen = true}}, // ESPN NBA Basketball 2k4
    {0x53450030, {.widescreen = true}}, // ESPN NFL 2K5
    {0x53450022, {.widescreen = true}}, // ESPN NFL Football
    {0x5345002c, {.widescreen = true}}, // ESPN NFL Football
    {0x4b4e0003, {.widescreen = true}}, // ESPN NFL PrimeTime 2002
    {0x54510025, {.widescreen = true}}, // Evil Dead: Regeneration
    {0x545400b0, {.widescreen = true}}, // Family Guy Video Game!
    {0x55530008, {.widescreen = true}}, // Far Cry Instincts
    {0x45410078, {.widescreen = true}}, // FIFA 2006
    {0x454100a6, {.widescreen = true}}, // FIFA 2007
    {0x45410072, {.widescreen = true}}, // FIFA Street
    {0x45410085, {.widescreen = true}}, // FIFA Street 2
    {0x4541009c, {.widescreen = true}}, // FIFA World Cup 2006
    {0x454d0020, {.widescreen = true}}, // FlatOut 2
    {0x5a44019d, {.widescreen = true}}, // FlatOut 2
    {0x4d53006e, {.widescreen = true}}, // Forza Motorsport
    {0x584c0014, {.widescreen = true}}, // Forza Motorsport
    {0x584c8014, {.widescreen = true}}, // Forza Motorsport
    {0x4541002a, {.widescreen = true}}, // Freedom Fighters
    {0x4541002e, {.widescreen = true}}, // Freedom Fighters
    {0x43560007, {.widescreen = true}}, // Future Tactics: The Uprising
    {0x49470039, {.widescreen = true}}, // Godzilla: Destroy All Monsters Melee
    {0x4d530053, {.widescreen = true}}, // Grabbed by the Ghoulies
    {0x5454000e, {.widescreen = true}}, // Grand Theft Auto III
    {0x54540082, {.widescreen = true}}, // Grand Theft Auto: San Andreas
    {0x54540086, {.widescreen = true}}, // Grand Theft Auto: San Andreas
    {0x54540095, {.widescreen = true}}, // Grand Theft Auto: San Andreas
    {0x545400a3, {.widescreen = true}}, // Grand Theft Auto: San Andreas
    {0x545400a4, {.widescreen = true}}, // Grand Theft Auto: San Andreas
    {0x5454000f, {.widescreen = true}}, // Grand Theft Auto: Vice City
    {0x54540073, {.widescreen = true}}, // Grand Theft Auto: Vice City
    {0x4d57000d, {.drive_timing = 2}}, // Gravity Games Bike: Street. Vert. Dirt.
    {0x4156004b, {.widescreen = true}}, // GUN
    {0x45410091, {.widescreen = true, .x87_follows_control_word = true}}, // Half-Life 2
    {0x4d530064, {.widescreen = true}}, // Halo 2
    {0x45530009, {.widescreen = true, .drive_timing = 2}}, // Hitman 2: Silent Assassin
    {0x534300fa, {.widescreen = true}}, // Hitman: Blood Money
    {0x4e4d000f, {.widescreen = true}}, // I-Ninja
    {0x5655004b, {.widescreen = true}}, // Ice Age 2: The Meltdown
    {0x56550039, {.widescreen = true}}, // The Incredible Hulk: Ultimate Destruction
    {0x4947007b, {.widescreen = true}}, // Indigo Prophecy/Fahrenheit
    {0x5345000a, {.x87_follows_control_word = true}}, // JSRF: Jet Set Radio Future
    {0x57520001, {.widescreen = true}}, // Justice League Heroes
    {0x4b4e0025, {.microphone = microphone_need::karaoke}}, // Karaoke Revolution
    {0x4e4d000b, {.widescreen = true}}, // Kill Switch
    {0x504c0006, {.widescreen = true}}, // Kingdom Under Fire: Heroes
    {0x4d490004, {.fixes = knights_fixes}}, // Knight's Apprentice: Memorick's Adventures
    {0x4553000f, {.widescreen = true}}, // Legacy of Kain: Defiance
    {0x4c41001f, {.widescreen = true}}, // Lego Star Wars II: The Original Trilogy
    {0x56550031, {.widescreen = true}}, // Leisure Suit Larry: Magna Cum Laude
    {0x53450037, {.widescreen = true}}, // Major League Baseball 2K5
    {0x4253000a, {.widescreen = true}}, // Malice
    {0x584d0002, {.widescreen = true}}, // Malice
    {0x4156005c, {.widescreen = true}}, // Marvel: Ultimate Alliance
    {0x4156000b, {.zeta_stores = NVxx::zeta_store::uncompressed}}, // Mat Hoffman's Pro BMX 2
    {0x5454000c, {.widescreen = true}}, // Max Payne 2
    {0x4d53006b, {.widescreen = true}}, // MechAssault 2: Lone Wolf
    {0x4d5300ca, {.widescreen = true}}, // MechAssault 2: Lone Wolf
    {0x56550019, {.widescreen = true}}, // Men of Valor
    {0x56550040, {.widescreen = true}}, // Men of Valor
    {0x4c410015, {.widescreen = true}}, // Mercenaries: Playground of Destruction
    {0x54540079, {.widescreen = true}}, // Midnight Club 3: DUB Edition
    {0x54540008, {.widescreen = true}}, // Midnight Club II
    {0x4d570034, {.widescreen = true}}, // Mortal Kombat: Armageddon
    {0x4d570019, {.widescreen = true}}, // Mortal Kombat: Deception
    {0x4d570023, {.widescreen = true}}, // Mortal Kombat: Deception
    {0x45410045, {.widescreen = true}}, // MVP Baseball 2004
    {0x45410056, {.widescreen = true}}, // MVP Baseball 2005
    {0x4541008d, {.widescreen = true}}, // MVP NCAA Baseball 2006
    {0x54510021, {.widescreen = true}}, // MX Unleashed
    {0x545100ed, {.widescreen = true}}, // MX vs. ATV Unleashed
    {0x45410053, {.widescreen = true}}, // NASCAR 2005: Chase for the Cup
    {0x4d570024, {.drive_timing = 2}}, // Narc
    {0x45410002, {.widescreen = true}}, // NASCAR Thunder 2002
    {0x53450013, {.widescreen = true}}, // NBA 2K3
    {0x5345001e, {.widescreen = true}}, // NBA 2K3
    {0x54540090, {.widescreen = true}}, // NBA 2K6
    {0x545400a1, {.widescreen = true}}, // NBA 2K6
    {0x545400ae, {.widescreen = true}}, // NBA 2K7
    {0x4d570010, {.widescreen = true}}, // NBA Ballers
    {0x454100a1, {.widescreen = true}}, // NBA Live 07
    {0x4541007a, {.widescreen = true}}, // NBA Live 2006
    {0x4541005a, {.widescreen = true}}, // Need for Speed: Underground 2
    {0x4541006f, {.widescreen = true}}, // Need for Speed: Underground 2
    {0x45410071, {.widescreen = true}}, // Need for Speed: Underground 2
    {0x54430003, {.widescreen = true}}, // Ninja Gaiden
    {0x5443000d, {.widescreen = true}}, // Ninja Gaiden Black
    {0x53450088, {.widescreen = true}}, // OutRun 2006: Coast 2 Coast
    {0x53450036, {.widescreen = true}}, // OutRun2
    {0x4947002b, {.widescreen = true}}, // Panzer Dragoon Orta
    {0x53450007, {.widescreen = true}}, // Panzer Dragoon Orta
    {0x5345001c, {.widescreen = true}}, // Panzer Dragoon Orta
    {0x4253000b, {.widescreen = true}}, // Powerdrome
    {0x55530058, {.widescreen = true}}, // Prince of Persia: The Two Thrones
    {0x5553003b, {.widescreen = true}}, // Prince of Persia: Warrior Within
    {0x4d53004b, {.widescreen = true}}, // Project Gotham Racing 2
    {0x4d530079, {.widescreen = true}}, // Project Gotham Racing 2
    {0x54510018, {.widescreen = true}}, // The Punisher
    {0x4d53000f, {.widescreen = true}}, // Rallisport Challenge
    {0x4d530033, {.widescreen = true}}, // Rallisport Challenge
    {0x4d530039, {.widescreen = true}}, // Rallisport Challenge 2
    {0x5454001a, {.widescreen = true}}, // Red Dead Revolver
    {0x41560010, {.widescreen = true}}, // Return to Castle Wolfenstein: Tides or War
    {0x4d570018, {.widescreen = true}}, // Roadkill
    {0x5454001b, {.widescreen = true}}, // Robotech: Invasion
    {0x5454007f, {.widescreen = true}}, // Robotech: Invasion
    {0x52410007, {.widescreen = true}}, // Rocky
    {0x55530014, {.widescreen = true}}, // Rocky
    {0x49500006, {.widescreen = true}}, // Run Like Hell
    {0x5655003f, {.widescreen = true}}, // Scarface
    {0x5451001f, {.widescreen = true}}, // Scooby-Doo! Night of 100 Frights
    {0x454c0001, {.widescreen = true}}, // Scrapland
    {0x4947002c, {.widescreen = true}}, // Sega GT 2002
    {0x53450003, {.widescreen = true}}, // Sega GT 2002
    {0x53450021, {.widescreen = true}}, // Sega GT Online
    {0x54540004, {.clock_edges_owed = true}}, // Serious Sam
    {0x4d500002, {.widescreen = true}}, // Shikigami no Shiro
    {0x4143001d, {.widescreen = true}}, // Showdown: Legends of Wrestling
    {0x5454008f, {.widescreen = true}}, // Sid Meier's Pirates!
    {0x56550015, {.widescreen = true}}, // The Simpsons: Hit and Run
    {0x4541038b, {.widescreen = true}}, // Sims 2, The
    {0x45410043, {.widescreen = true}}, // Sims, The: Bustin' Out
    {0x4d49000d, {.widescreen = true}}, // Sniper Elite
    {0x534e0001, {.drive_timing = 2, .gpu_time = gpu_timing::instant, .keep_texture_versions = true}}, // SNK vs. Capcom: SVC Chaos
    {0x4e4d0003, {.widescreen = true}}, // Soul Calibur II
    {0x4143000b, {.widescreen = true}}, // Speed Kings
    {0x54510023, {.widescreen = true}}, // Sphinx and the Cursed Mummy
    {0x4947001b, {.zeta_stores = NVxx::zeta_store::uncompressed}}, // Splashdown
    {0x54510027, {.widescreen = true}}, // The Spongebob Squarepants Movie
    {0x5454007c, {.widescreen = true}}, // Spy Vs. Spy
    {0x54540084, {.widescreen = true}}, // Spy Vs. Spy
    {0x56550034, {.widescreen = true}}, // Spyro: A Hero's Tail
    {0x4541003c, {.widescreen = true}}, // SSX 3
    {0x45410082, {.widescreen = true}}, // SSX on Tour
    {0x4c41000b, {.widescreen = true}}, // Star Wars Jedi Knight: Jedi Academy
    {0x4c410011, {.widescreen = true}}, // Star Wars: Battlefront
    {0x4c41001a, {.widescreen = true}}, // Star Wars: Battlefront II
    {0x4c410014, {.drive_timing = 2}}, // Star Wars: Knights of the Old Republic II
    {0x4c410013, {.widescreen = true, .gpu_time = gpu_timing::host, .pictures_a_vblank = 1}}, // Star Wars: Republic Commando
    {0x4c410019, {.widescreen = true, .gpu_time = gpu_timing::host, .pictures_a_vblank = 1}}, // Star Wars: Republic Commando
    {0x54540006, {.widescreen = true}}, // State of Emergency
    {0x43430002, {.widescreen = true}}, // Steel Battalion
    {0x43430009, {.widescreen = true}}, // Steel Battalion: Line of Contact
    {0x48500001, {.widescreen = true}}, // Stolen
    {0x41560003, {.widescreen = true}}, // Street Hoops
    {0x4d57002c, {.widescreen = true}}, // The Suffering: Ties That Bind
    {0x53450038, {.widescreen = true}}, // Super Monkey Ball Deluxe
    {0x4d490006, {.widescreen = true}}, // Syberia
    {0x5443000e, {.widescreen = true}}, // Tecmo Arcade Classics
    {0x46530005, {.drive_timing = 2}}, // Tenchu 3: Kaiki no Shou
    {0x41560026, {.drive_timing = 2}}, // Tenchu: Return from Darkness
    {0x41560036, {.drive_timing = 2}}, // Tenchu: Return from Darkness
    {0x4947003b, {.widescreen = true}}, // Terminator 3: Rise of the Machines
    {0x49470007, {.widescreen = true}}, // Test Drive
    {0x45410066, {.widescreen = true}}, // TimeSplitters: Future Perfect
    {0x4b4e0020, {.widescreen = true}}, // TMNT: Mutant Melee
    {0x5345000f, {.widescreen = true}}, // ToeJam & Earl III: Mission to Earth
    {0x55530038, {.widescreen = true}}, // Tom Clancy's Splinter Cell: Chaos Theory
    {0x55530041, {.widescreen = true}}, // Tom Clancy's Splinter Cell: Chaos Theory
    {0x5553005e, {.widescreen = true}}, // Tom Clancy's Splinter Cell: Double Agent
    {0x534300fd, {.widescreen = true, .gpu_time = gpu_timing::instant}}, // Tomb Raider: Legend
    {0x41560049, {.widescreen = true}}, // Tony Hawk's American Wasteland
    {0x41560017, {.widescreen = true}}, // Tony Hawk's Pro Skater 4
    {0x4156005e, {.widescreen = true}}, // Tony Hawk's Project 8
    {0x4156002d, {.widescreen = true}}, // Tony Hawk's Underground
    {0x4156003c, {.widescreen = true}}, // Tony Hawk's Underground 2
    {0x4d530035, {.widescreen = true}}, // Top Spin
    {0x53430010, {.widescreen = true}}, // Total Overdose
    {0x41560045, {.widescreen = true}}, // True Crime: New York City
    {0x4156000e, {.widescreen = true}}, // True Crime: Streets of LA
    {0x45410029, {.widescreen = true}}, // Ty the Tasmanian Tiger
    {0x45410063, {.widescreen = true}}, // Ty the Tasmanian Tiger 2: Bush Rescue
    {0x41560055, {.widescreen = true}}, // Ty the Tasmanian Tiger 3: Night of the Quinkan
    {0x4d4a000c, {.drive_timing = 2}}, // Ultra Bust-a-Move
    {0x45410060, {.widescreen = true}}, // The Urbz: Sims In The City
    {0x49470034, {.widescreen = true}}, // V-Rally 3
    {0x54540016, {.widescreen = true}}, // Virtual Pool
    {0x424d0003, {.widescreen = true}}, // Wallace & Gromit in Project Zoo
    {0x4b4e0034, {.widescreen = true}}, // Wallace & Gromit: The Curse of the Were-Rabbit
    {0x5454009b, {.widescreen = true}}, // The Warriors
    {0x4b4e002f, {.widescreen = true}}, // Winning Eleven 9
    {0x4756000b, {.widescreen = true}}, // World War II Combat: Iwo Jima
    {0x5451000d, {.widescreen = true}}, // WWE Raw 2
    {0x4156001e, {.widescreen = true}}, // X-Men Legends
    {0x41560047, {.widescreen = true}}, // X-Men Legends 2: Rise of Apocalypse
    {0x4d53005a, {.fixes = music_mixer_fixes}}, // Xbox Music Mixer
    {0x4b4e0038, {.drive_timing = 2}}, // Xiaolin Showdown
    {0xffff0002, {.zeta_stores = NVxx::zeta_store::copied}}, // nxdk's homebrew, one id for all of it: the graphics tests copy depths
};
constexpr bool title_ids_unique() {
    for (size_t a = 0; a < std::size(titles); ++a)
        for (size_t b = a + 1; b < std::size(titles); ++b)
            if (titles[a].id == titles[b].id) return false;
    return true;
}

static_assert(title_ids_unique(), "a title ID has two rows in titles[]");

// An XDVDFS directory entry: its file's first sector and size, and its attributes, 10h a directory.
struct dir_entry { u64 sector{}, bytes{}; u8 attributes{}; };

// A directory is a binary tree of entries, each four-byte aligned: left and right subtrees in
// dwords, sector, size, attributes, name length, name.
std::optional<dir_entry> find_entry(const partition_reader &read, u64 size, u64 sector, u64 bytes,
                                    std::string_view name) {
    if (!bytes || bytes > (1u << 20) || sector * sector_bytes + bytes > size) return {};
    std::vector<u8> listing(bytes);
    if (!read(sector * sector_bytes, listing.data(), bytes)) return {};
    const u8 *directory = listing.data();
    std::vector<u32> pending{0};
    for (u32 visited = 0; !pending.empty() && visited < 4096; ++visited) {
        const u32 at = pending.back();
        pending.pop_back();
        if (at + 14 > bytes) continue;
        const u8 *entry = directory + at;
        const u32 name_bytes = entry[13];
        if (at + 14 + name_bytes > bytes) continue;
        if (name_bytes == name.size()) {
            bool match = true;
            for (u32 n = 0; n < name_bytes && match; ++n)
                match = std::tolower(entry[14 + n]) == std::tolower(static_cast<u8>(name[n]));
            if (match) return dir_entry{le32(entry + 4), le32(entry + 8), entry[12]};
        }
        for (const u16 child : {le16(entry), le16(entry + 2)})
            if (child && child != 0xffff) pending.push_back(static_cast<u32>(child) * 4);
    }
    return {};
}

std::optional<dir_entry> find_path(const partition_reader &read, u64 size, std::string_view path) {
    u8 descriptor[0x20];
    if (!read(descriptor_offset, descriptor, sizeof descriptor)) return {};
    dir_entry directory{le32(descriptor + 0x14), le32(descriptor + 0x18), 0x10};
    for (;;) {
        const size_t slash = path.find('/');
        const auto found = find_entry(read, size, directory.sector, directory.bytes, path.substr(0, slash));
        if (!found || slash == std::string_view::npos) return found;
        if (!(found->attributes & 0x10)) return {};
        directory = *found;
        path.remove_prefix(slash + 1);
    }
}
}

std::vector<u8> read_disc_xbe(const partition_reader &read, u64 size) {
    char magic[20];
    if (size < descriptor_offset + sector_bytes || !read(descriptor_offset, magic, sizeof magic) ||
        std::memcmp(magic, "MICROSOFT*XBOX*MEDIA", 20))
        return {};
    const auto file = find_path(read, size, "default.xbe");
    if (!file || !file->bytes || file->bytes > (64u << 20) || file->sector * sector_bytes + file->bytes > size) return {};
    std::vector<u8> bytes(file->bytes);
    if (!read(file->sector * sector_bytes, bytes.data(), bytes.size())) return {};
    return bytes;
}

void core::prepare_user_patches(const partition_reader &read, u64 size, title_info &title) {
    std::vector<u8> xbe;
    std::string hash;
    if (user_patches_for && title.id) {
        xbe = read_disc_xbe(read, size);
        if (!xbe.empty())
            for (u8 b : sha1::hash(xbe)) {
                char two[3];
                std::snprintf(two, sizeof two, "%02x", b);
                hash += two;
            }
    }
    {
        std::lock_guard hold(user_fixes_lock);
        disc_xbe_title = xbe.empty() ? 0 : title.id;
        disc_xbe = std::move(xbe);
        disc_xbe_sha1 = std::move(hash);
        disc_title_widescreen = title.widescreen;
    }
    if (plan_user_patches(true)) title.widescreen = true;
}

bool core::plan_user_patches(bool inserting) {
    u32 id;
    std::string hash;
    {
        std::lock_guard hold(user_fixes_lock);
        id = disc_xbe_title;
        hash = disc_xbe_sha1;
    }
    // The frontend reads its files outside the lock.
    const std::vector<user_patch> patches = id && user_patches_for ? user_patches_for(id, hash) : std::vector<user_patch>{};
    std::lock_guard hold(user_fixes_lock);
    std::vector<title_fix_state> fixes;
    std::vector<user_patch_status> statuses;
    bool wide = false;
    for (const user_patch &patch : patches) {
        const xbe_patch::plan plan = xbe_patch::plan_patch(disc_xbe, patch.bytes);
        user_patch_status &status = statuses.emplace_back();
        status.name = patch.name;
        status.ok = plan.ok;
        status.widescreen = patch.widescreen;
        status.wants_128mb = plan.wants_128mb;
        status.sites = plan.sites.size();
        if (!plan.ok) {
            status.result = plan.error;
            std::fprintf(stderr, "[xbox] patch left out: %s: %s\n", patch.name.c_str(), plan.error.c_str());
            continue;
        }
        title_fix_state &fix = fixes.emplace_back();
        fix.what = "patch " + patch.name;
        fix.user = true;
        fix.widescreen = patch.widescreen;
        fix.title = id;
        for (const xbe_patch::site &site : plan.sites) fix.sites.push_back({site.address, site.was, site.now});
        std::string sections;
        for (const std::string &name : plan.sections) sections += (sections.empty() ? "" : ", ") + name;
        status.result = std::to_string(plan.changed_bytes) + (plan.changed_bytes == 1 ? " byte" : " bytes") + " in " +
                        (sections.empty() ? "the header" : sections) + (plan.header_bytes && !sections.empty() ? " and the header" : "") +
                        (plan.wants_128mb ? "; made for a 128 MB console, so the game may run short of memory" : "");
        std::fprintf(stderr, "[xbox] patch ready: %s (%zu sites, %s)%s\n", patch.name.c_str(), plan.sites.size(), status.result.c_str(),
                     patch.widescreen ? ", draws 16:9" : "");
        wide |= patch.widescreen;
    }
    user_patch_statuses = std::move(statuses);
    if (!inserting) {
        // Never into the running game: its code is already in memory, and bytes changed under it can stop it.
        pending_user_fixes = std::move(fixes);
        pending_user_widescreen = wide;
        user_fixes_pending = true;
        return wide;
    }
    pending_user_fixes.clear();
    user_fixes_pending = false;
    if (!fixes.empty() || !user_fixes.empty()) {
        user_fixes = std::move(fixes);
        user_fixes_generation.fetch_add(1, std::memory_order_release);
    }
    return wide;
}

void core::replan_user_patches() {
    plan_user_patches(false);
}

void core::adopt_pending_user_patches() {
    std::lock_guard hold(user_fixes_lock);
    if (!user_fixes_pending) return;
    user_fixes = std::move(pending_user_fixes);
    pending_user_fixes.clear();
    user_fixes_pending = false;
    user_fixes_generation.fetch_add(1, std::memory_order_release);
    disc_widescreen.store(!disc_title || disc_title_widescreen || pending_user_widescreen, std::memory_order_relaxed);
}

std::vector<core::user_patch_status> core::patch_statuses(u32 &title_id, std::string &xbe_sha1) {
    std::lock_guard hold(user_fixes_lock);
    title_id = disc_xbe_title;
    xbe_sha1 = disc_xbe_sha1;
    return user_patch_statuses;
}

title_info read_disc_title(const u8 *partition, u64 size) {
    if (!partition) return {};
    return read_disc_title([&](u64 offset, void *out, u64 bytes) {
        if (offset > size || bytes > size - offset) return false;
        std::memcpy(out, partition + offset, bytes);
        return true;
    }, size);
}

title_info read_disc_title(const partition_reader &read, u64 size) {
    title_info title;
    if (size < descriptor_offset + sector_bytes) return title;
    char magic[20];
    if (!read(descriptor_offset, magic, sizeof magic) || std::memcmp(magic, "MICROSOFT*XBOX*MEDIA", 20)) return title;
    const auto file = find_path(read, size, "default.xbe");
    if (!file || file->bytes < 0x11c || file->sector * sector_bytes + file->bytes > size) return title;
    const u64 xbe_at = file->sector * sector_bytes;
    u8 header[0x11c];
    if (!read(xbe_at, header, sizeof header) || std::memcmp(header, "XBEH", 4)) return title;
    const u32 base = le32(header + 0x104), certificate = le32(header + 0x118);
    // The certificate: size, time stamp, title ID, then the name in forty UTF-16 characters.
    if (certificate < base || static_cast<u64>(certificate - base) + 0x0c + 80 > file->bytes) return title;
    u8 cert[0x0c + 80];
    if (!read(xbe_at + (certificate - base), cert, sizeof cert)) return title;
    for (u32 n = 0; n < 40; ++n) {
        const u16 c = le16(cert + 0x0c + n * 2);
        if (!c) break;
        title.name += c < 0x80 ? static_cast<char>(c) : '?';
    }
    title.id = le32(cert + 0x08);
    // The game region, at +A0h past the alternate title IDs and the allowed media. Its top bit,
    // manufacturing, is no console's region.
    u8 region[4];
    if (static_cast<u64>(certificate - base) + 0xa4 <= file->bytes && read(xbe_at + (certificate - base) + 0xa0, region, 4))
        title.regions = le32(region) & 7;
    u8 keys[0x1d0 - 0x5c];
    if (static_cast<u64>(certificate - base) + 0x1d0 <= file->bytes &&
        read(xbe_at + (certificate - base) + 0x5c, keys, sizeof keys)) {
        std::copy_n(keys + (0xc0 - 0x5c), 16, title.signature_key.begin());
        for (u32 n = 0; n < 16; ++n) {
            title.alternate_ids[n] = le32(keys + 4 * n);
            std::copy_n(keys + (0xd0 - 0x5c) + 16 * n, 16, title.alternate_signature_keys[n].begin());
        }
    }
    const title_quirks quirks = quirks_of(title.id);
    title.widescreen = quirks.widescreen || (quirks.widescreen_file && find_path(read, size, quirks.widescreen_file));
    return title;
}

title_quirks quirks_of(u32 title_id) {
    for (const auto &title : titles)
        if (title.id == title_id) return title.quirks;
    // SNK's titles (publisher SN) load big images while the boot animation still holds its memory, and a drive that
    // answers sooner than the console's leaves the animation's last effect none (Samurai Shodown V, The King of
    // Fighters 2002 and 2003): they all get the drives' real timing.
    if (title_id >> 16 == 0x534e) return {.drive_timing = 2, .keep_texture_versions = true};
    return {};
}

void core::set_disc_title(const title_info &title) {
    disc_title_serial.fetch_add(1, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);
    disc_title = title.id;
    std::snprintf(disc_title_name, sizeof disc_title_name, "%s", title.id ? title.name.c_str() : "");
    disc_title_serial.fetch_add(1, std::memory_order_release);
    const bool follows = quirks_of(title.id).x87_follows_control_word;
    x87_precision_request.store(follows ? X87::core::NATIVE_MIXED : X87::core::NATIVE_FP32, std::memory_order_release);
    disc_widescreen.store(!title.id || title.widescreen, std::memory_order_relaxed);
    disc_regions.store(title.id ? title.regions : 0, std::memory_order_relaxed);
    title_fixes_request.store(title.id, std::memory_order_release);
    title_drive_timing = quirks_of(title.id).drive_timing;
    title_flip_interval = quirks_of(title.id).flip_interval;
    title_pictures_a_vblank.store(quirks_of(title.id).pictures_a_vblank, std::memory_order_relaxed);
    title_clock_edges_owed = quirks_of(title.id).clock_edges_owed;
    lpc.clock_edges_owed = 0;
    title_gpu_timing.store(quirks_of(title.id).gpu_time, std::memory_order_relaxed);
    gpu_timing_changed.store(true, std::memory_order_release);
    gpu.zeta_stores.store(quirks_of(title.id).zeta_stores, std::memory_order_relaxed);
    gpu.keep_texture_versions.store(quirks_of(title.id).keep_texture_versions, std::memory_order_relaxed);
    drive_timing_mode = title_drive_timing >= 0 ? static_cast<drive_timing>(title_drive_timing) : drive_timing_option;
    static const char *const timing_names[3] = {"Instant", "Fast", "Realistic"};
    std::string regions;
    for (const auto &[bit, place] : {std::pair{1u, "North America"}, {2u, "Japan"}, {4u, "Europe/rest of the world"}})
        if (title.regions & bit) regions += (regions.empty() ? ", for " : " and ") + std::string(place);
    if (title.id)
        std::fprintf(stderr, "[xbox] disc: %s (title %08x)%s%s%s%s%s%s%s%s%s%s%s%s%s\n", title.name.c_str(), title.id, regions.c_str(),
                     title.widescreen ? ", draws widescreen" : "",
                     follows ? ", x87 at the control word's precision" : "",
                     quirks_of(title.id).fixes.empty() ? "" : ", fixes to its code",
                     title_flip_interval ? ", paces its own flips" : "",
                     title_pictures_a_vblank.load(std::memory_order_relaxed) ? ", its pictures a vblank limited" : "",
                     title_drive_timing >= 0 ? ", drive timing " : "",
                     title_drive_timing >= 0 ? timing_names[title_drive_timing] : "",
                     quirks_of(title.id).gpu_time == gpu_timing::slow ? ", simulated GPU (slow)" : "",
                     quirks_of(title.id).zeta_stores != NVxx::zeta_store::none ? ", depth buffers stored when read" : "",
                     quirks_of(title.id).exact_edges ? ", edges sampled as at 1x" : "",
                     quirks_of(title.id).keep_texture_versions ? ", textures kept as drawn for CPU writes over them" : "",
                     title_clock_edges_owed ? ", timer edges merged in a host's hold delivered after it" : "");
    if (before_first_frame()) apply_console_options();
}

// A title that paces its own flips: its vblank handler reads its variable before each vblank. Under a limit it is held
// at least at the limit's interval; at 60 a second at 1, so a title that drops itself to 30 when its frames run long
// (Riddick) keeps flipping at every vblank it can. Left alone unless it holds an interval (1-4): another release.
void core::keep_title_flip_interval() {
    u32 physical;
    const u32 limit = gpu.present_interval;
    if (!title_flip_interval || !limit || (title_flip_interval & 0xfffu) > 0xffcu || !linear_physical(title_flip_interval, physical))
        return;
    u32 interval;
    std::memcpy(&interval, ram_at(physical), 4);
    if (interval >= 1 && interval <= 4 && (limit == 1 ? interval > 1 : interval < limit)) std::memcpy(ram_at(physical), &limit, 4);
}

bool core::linear_physical(u32 linear, u32 &physical) {
    return cpu.peek_translate(linear, physical) && physical < ram_size;
}

// The disc title's image is loaded where images run, 10000h: the kernel's own animation is over.
bool core::title_loaded() {
    if (!disc_title) return false;
    const auto word = [&](u32 linear, u32 &value) {
        u32 physical;
        if ((linear & 0xfffu) > 0xffcu || !linear_physical(linear, physical)) return false;
        std::memcpy(&value, ram_at(physical), 4);
        return true;
    };
    constexpr u32 image = 0x10000u;
    u32 magic, base, certificate, id;
    return word(image, magic) && magic == 0x48454258u /* XBEH */ && word(image + 0x104, base) && base == image &&
           word(image + 0x118, certificate) && word(certificate + 8, id) && id == disc_title;
}

bool core::title_runs(u32 title_id, bool watched) {
    const auto word = [&](u32 linear, u32 &value) {
        u32 physical;
        if ((linear & 0xfffu) > 0xffcu || !linear_physical(linear, physical)) return false;
        std::memcpy(&value, ram_at(physical), 4);
        return true;
    };
    constexpr u32 image = 0x10000u;
    u32 magic, base, size, certificate, id;
    if (!word(image, magic) || magic != 0x48454258u /* XBEH */ || !word(image + 0x104, base) || base != image ||
        !word(image + 0x10c, size) || !word(image + 0x118, certificate) || !word(certificate + 8, id) ||
        id != title_id) {
        title_image_size = 0;
        title_entered = false;
        title_eip_watch = watched ? 0 : ram_size;
        return false;
    }
    title_image_size = size;
    if (!title_entered && cpu.regs.EIP >= base && cpu.regs.EIP - base < size) enter_title(watched);
    title_eip_watch = title_entered ? 0 : size;
    return title_entered;
}

void core::enter_title(bool watched) {
    title_entered = true;
    title_eip_watch = 0;
    title_entry_frame = watched ? frames : ~static_cast<u64>(0);
    title_entry_unwatched = !watched;
    for (title_fix_state &fix : title_fixes) fix.refused = false;
}

void core::apply_title_fixes() {
    const u32 title = title_fixes_request.load(std::memory_order_acquire);
    const u32 generation = user_fixes_generation.load(std::memory_order_acquire);
    if (title != title_fixes_for || generation != user_fixes_seen) {
        title_fixes_for = title;
        user_fixes_seen = generation;
        title_fixes.clear();
        title_entered = false;
        title_eip_watch = 0;
        static const bool own = [] {
            const char *v = test_env("XBOX_TITLE_FIXES");
            return !v || std::atoi(v) != 0;
        }();
        // Only a fix's own 0F FF 01 is a call, a native host service; every other 0F FF stays #UD.
        const u32 halt_call = title && own ? quirks_of(title).halt_call : 0;
        X86::native_hypercall_header header{};
        if (halt_call) {
            header.image_base = halt_call;
            header.image_size = 3;
            header.registered = true;
        }
        std::memcpy(cpu.hypercall_acceleration.bytes.data(), &header, sizeof header);
        cpu.hyper_ctx = this;
        cpu.hypercall = halt_call ? &core::title_hypercall : nullptr;
        cpu.set_native_hypercall_planner(halt_call ? &core::title_hypercall_plan : nullptr);
        if (title && own)
            for (const title_fix &fix : quirks_of(title).fixes) {
                title_fix_state &state = title_fixes.emplace_back();
                state.what = fix.what;
                for (const code_site &site : fix.sites)
                    state.sites.push_back({site.address, {site.was.begin(), site.was.end()},
                                           {site.now.begin(), site.now.end()}});
            }
        if (const char *test = test_env("XBOX_TITLE_PATCH"); title && test && *test) {
            title_fix_state state{.what = "XBOX_TITLE_PATCH"};
            const auto bytes = [](std::string_view hex, std::vector<u8> &out) {
                if (hex.size() % 2) return false;
                for (size_t n = 0; n < hex.size(); n += 2) {
                    const auto digit = [](char c) { return c >= '0' && c <= '9' ? c - '0' : (c | 0x20) >= 'a' && (c | 0x20) <= 'f' ? (c | 0x20) - 'a' + 10 : -1; };
                    const i32 hi = digit(hex[n]), lo = digit(hex[n + 1]);
                    if (hi < 0 || lo < 0) return false;
                    out.push_back(static_cast<u8>(hi << 4 | lo));
                }
                return !out.empty();
            };
            bool ok = true;
            for (std::string_view rest = test; ok && !rest.empty();) {
                const size_t end = std::min(rest.find(';'), rest.size());
                const std::string_view one = rest.substr(0, end);
                rest.remove_prefix(std::min(end + 1, rest.size()));
                const size_t a = one.find(':'), b = a == one.npos ? a : one.find(':', a + 1);
                title_fix_state::site site{};
                ok = b != one.npos && bytes(one.substr(a + 1, b - a - 1), site.was) &&
                     bytes(one.substr(b + 1), site.now) && site.was.size() == site.now.size();
                if (ok) site.address = static_cast<u32>(std::strtoul(std::string(one.substr(0, a)).c_str(), nullptr, 16));
                state.sites.push_back(std::move(site));
            }
            if (ok) title_fixes.push_back(std::move(state));
            else std::fprintf(stderr, "[xbox] XBOX_TITLE_PATCH: expected <address>:<was>:<now>[;...] in hex\n");
        }
        if (title) {
            std::lock_guard hold(user_fixes_lock);
            for (const title_fix_state &fix : user_fixes)
                if (fix.title == title) title_fixes.push_back(fix);
        }
    }
    if (title_fixes.empty() || !title_runs(title, false)) {
        if (!title_fixes.empty() && title_image_size) apply_fixes_before_entry();
        patch_widescreen.store(false, std::memory_order_relaxed);
        return;
    }
    const bool entering = frames == title_entry_frame;
    const u32 eip = cpu.regs.EIP;
    for (title_fix_state &fix : title_fixes) {
        if (fix.refused) continue;
        bool all_now = true, inside = false;
        const char *mismatch = nullptr;
        u32 mismatch_at = 0;
        for (const auto &site : fix.sites) {
            if (eip > site.address && eip - site.address < site.was.size()) inside = true;
            for (u32 n = 0; n < site.was.size();) {
                const u32 linear = site.address + n, run = std::min<u32>(static_cast<u32>(site.was.size()) - n, 0x1000u - (linear & 0xfffu));
                u32 physical;
                if (!linear_physical(linear, physical)) {
                    all_now = false;
                    if (!mismatch) {
                        mismatch = "is not mapped";
                        mismatch_at = linear;
                    }
                    break;
                }
                const u8 *held = ram_at(physical);
                const bool now = !std::memcmp(held, site.now.data() + n, run);
                if (!now) all_now = false;
                if (!now && std::memcmp(held, site.was.data() + n, run) && !mismatch) {
                    mismatch = "holds other bytes";
                    mismatch_at = linear;
                }
                n += run;
            }
        }
        if (all_now) {
            if (!fix.applied) std::fprintf(stderr, "[xbox] title fix in place: %s\n", fix.what.c_str());
            fix.applied = fix.in_place = true;
            if (fix.user) network_held_by_patch = true;
            continue;
        }
        // It was there a moment ago: the title starts itself again (NASCAR Heat 2002, 8 s in), its image being loaded over the
        // one that ran, whose header may stand all the while. Looked at anew from here on, as before a first start.
        if (fix.in_place) {
            title_entered = false;
            for (title_fix_state &each : title_fixes) each.in_place = false;
            return;
        }
        const bool unmapped = mismatch && !std::strcmp(mismatch, "is not mapped");
        if (mismatch && !unmapped) {
            std::fprintf(stderr, "[xbox] title fix left out: %s: %08x %s (another release?)\n", fix.what.c_str(), mismatch_at, mismatch);
            fix.refused = true;
            continue;
        }
        if (unmapped || inside) {
            if (!entering) {
                std::fprintf(stderr, "[xbox] title fix left out until the title starts again: %s (%s)\n", fix.what.c_str(),
                             unmapped ? "a site was not mapped as it started" : "the CPU stood inside a site as it started");
                fix.refused = true;
            }
            continue;
        }
        if (!entering) {
            std::fprintf(stderr, "[xbox] title fix left out until the title starts again: %s (%s)\n", fix.what.c_str(),
                         title_entry_unwatched ? "it was first found running at a frame's start" : "it is running already");
            fix.refused = true;
            continue;
        }
        for (const auto &site : fix.sites)
            for (u32 n = 0; n < site.now.size();) {
                const u32 linear = site.address + n, run = std::min<u32>(static_cast<u32>(site.now.size()) - n, 0x1000u - (linear & 0xfffu));
                u32 physical;
                (void)linear_physical(linear, physical);
                if (std::memcmp(ram_at(physical), site.now.data() + n, run))
                    X86::host_mmu::device_write(*this, physical, site.now.data() + n, run);
                n += run;
            }
        std::fprintf(stderr, "[xbox] title fix applied as the title started: %s (%zu sites, frame %llu)%s\n", fix.what.c_str(), fix.sites.size(),
                     static_cast<unsigned long long>(frames), fix.applied ? ", again" : "");
        fix.applied = fix.in_place = true;
        if (fix.user) network_held_by_patch = true;
    }
    bool wide = false;
    for (const title_fix_state &fix : title_fixes) wide |= fix.user && fix.widescreen && fix.applied && !fix.refused;
    patch_widescreen.store(wide, std::memory_order_relaxed);
}

// Between the image's load and the title's first instruction. Where a frame's work runs inside one of the CPU's longer
// runs, the title's start can come and go between two looks, and a fix found only later is left out. So a fix whose
// sites all lie in the title's image is written as soon as every site holds the bytes it was made for: code the title has
// not run yet cannot be caught halfway. A site still being loaded (not mapped, or other bytes) is looked at again next
// time; nothing is refused here. Fixes with a site outside the image (the kernel's) wait for the start, as before.
void core::apply_fixes_before_entry() {
    constexpr u32 image = 0x10000u;
    const u32 eip = cpu.regs.EIP;
    for (title_fix_state &fix : title_fixes) {
        if (fix.refused || fix.sites.empty()) continue;
        bool ready = true;
        for (const auto &site : fix.sites) {
            const u32 bytes = static_cast<u32>(site.was.size());
            if (site.address < image || site.address - image > title_image_size || title_image_size - (site.address - image) < bytes ||
                (eip >= site.address && eip - site.address < bytes)) {
                ready = false;
                break;
            }
            for (u32 n = 0; ready && n < bytes;) {
                const u32 linear = site.address + n, run = std::min<u32>(bytes - n, 0x1000u - (linear & 0xfffu));
                u32 physical;
                ready = linear_physical(linear, physical) && !std::memcmp(ram_at(physical), site.was.data() + n, run);
                n += run;
            }
            if (!ready) break;
        }
        if (!ready) continue;
        for (const auto &site : fix.sites)
            for (u32 n = 0; n < site.now.size();) {
                const u32 linear = site.address + n, run = std::min<u32>(static_cast<u32>(site.now.size()) - n, 0x1000u - (linear & 0xfffu));
                u32 physical;
                (void)linear_physical(linear, physical);
                X86::host_mmu::device_write(*this, physical, site.now.data() + n, run);
                n += run;
            }
        std::fprintf(stderr, "[xbox] title fix applied before the title started: %s (%zu sites, frame %llu)%s\n", fix.what.c_str(),
                     fix.sites.size(), static_cast<unsigned long long>(frames), fix.applied ? ", again" : "");
        fix.applied = fix.in_place = true;
        if (fix.user) network_held_by_patch = true;
    }
}

// 0F FF 01, ahead of a HLT a title's fix put in a loop that polls with nothing to wait on: the HLT wakes after the next
// device event as well as on an interrupt. A native host service in every tier.
bool core::title_hypercall(void *context, u8 fn) {
    if (fn != 0x01) return false;
    static_cast<core *>(context)->cpu.halt_wakes_at_event = true;
    return true;
}

bool core::title_hypercall_plan(u8 fn, X86::native_hypercall_plan &plan) {
    if (fn != 0x01) return false;
    plan.host_service = true;
    plan.cycles = 20;
    return true;
}
}
