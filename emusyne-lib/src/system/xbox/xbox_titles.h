#pragma once
#include "helpers/int.h"
#include <array>
#include <functional>
#include <span>
#include <string>
#include <vector>

namespace NVxx {
enum class zeta_store : u8;
}

namespace XBOX {
// A game disc's title: default.xbe in the root of its XDVDFS game partition, descriptor at
// sector 32, "MICROSOFT*XBOX*MEDIA"; the title ID and name its certificate carries.
struct title_info {
    u32 id{};
    std::string name;
    // The title draws anamorphic 16:9 when the dashboard's video setting is Widescreen (as the
    // dashboard and the kernel's boot animation do); otherwise it draws 4:3 whatever the setting.
    bool widescreen{};
    // The regions its certificate allows the title to run in: 1 North America, 2 Japan, 4 Europe and
    // the rest of the world, as an EEPROM's region bits.
    u32 regions{};
    // The certificate's signature key (+C0h) and its alternate title IDs (+5Ch, 0 for none) with their
    // signature keys (+D0h).
    std::array<u8, 16> signature_key{};
    std::array<u32, 16> alternate_ids{};
    std::array<std::array<u8, 16>, 16> alternate_signature_keys{};
};
title_info read_disc_title(const u8 *partition, u64 size);
using partition_reader = std::function<bool(u64 offset, void *out, u64 bytes)>;
title_info read_disc_title(const partition_reader &read, u64 size);
// default.xbe's bytes, or none.
std::vector<u8> read_disc_xbe(const partition_reader &read, u64 size);

// A patch to default.xbe the user turned on for a title (an IPS or BPS file; the frontend keeps them by title ID
// and default.xbe's SHA-1). widescreen: it makes the title draw 16:9.
struct user_patch {
    std::string name;
    std::vector<u8> bytes;
    bool widescreen{};
};

// Written in RAM, never on the disc: the kernel checks the image as it loads it.
struct code_site {
    u32 address;
    std::span<const u8> was, now;
};
struct title_fix {
    const char *what;
    std::span<const code_site> sites;
};

enum class gpu_timing : u8 { automatic, instant, slow, host };

// The microphone a title's play needs, in a controller's expansion slot: none, the karaoke microphone module
// (xbox.karaoke_microphone), or the Communicator's headset (xbox.communicator). A title that only offers voice chat or
// voice commands needs none.
enum class microphone_need : u8 { none, karaoke, communicator };

struct title_quirks {
    // It draws anamorphic 16:9 when the dashboard's video setting is Widescreen.
    bool widescreen{};
    const char *widescreen_file{};
    // Half-Life 2's collision code needs its doubles; JSRF's sparks fly as on a real x87 only with them; Doom 3 asks
    // for 64-bit precision throughout (control word 027Fh), and at 32 its player starts outside the map, in the black.
    bool x87_follows_control_word{};
    std::span<const title_fix> fixes;
    // Samurai Shodown V needs the DVD's spin-up: its 33.5 MB image, loaded while the boot animation
    // still holds its memory, leaves the animation's last effect none.
    i8 drive_timing{-1};
    // It loads while a busier thread waits for the GPU, which Direct3D does asleep or spinning by how far behind the
    // GPU's GET is: slow. It waits for the GPU's pushbuffer progress (PATT_COLOR0) between its sprites, hundreds of
    // times a frame, each wait a round trip to this computer's GPU: instant. In LLE it goes on with its own work while the
    // GPU draws, as on a console, where otherwise the machine would stand still for each answer: host.
    gpu_timing gpu_time{gpu_timing::automatic};
    // The variable its own vblank handler paces its flips by, in vblanks a frame (1 or 2), where it flips by itself:
    // its own 30 a second. Held in the push buffer, the frame reads to the title as a GPU over its time and its
    // dynamic resolution falls to its floor.
    u32 flip_interval{};
    // It presents without waiting for the display, many pictures a vblank where the GPU takes no time (LLE), and all but
    // one of them are drawn for nothing: the most it gets where the player chose no frame limit. More than one for a
    // game that loads a piece with each picture of its loading screens.
    u8 pictures_a_vblank{};
    // Where its fixes put 0F FF 01 ahead of a HLT in a loop that polls with nothing to wait on: that HLT wakes after the
    // next device event, an interrupt or not, and the loop looks at its variables again.
    u32 halt_call{};
    // Its water reads depths it drew back from memory as vertices (Rainbow Studios' water: Splashdown, Mat Hoffman's
    // Pro BMX 2): zeta memory gets the depths its draws wrote when something reads it (NVxx core::zeta_stores). A CPU
    // read of a zeta waits for the GPU, and some titles make one a frame (ESPN NBA 2K5): only the titles that need it.
    NVxx::zeta_store zeta_stores{};
    // Above 1x, a clip's edges sampled as at 1x, as under Accurate rendering: Blinx 2's movie, 640x480 of picture in
    // a 1024x512 buffer, otherwise bleeds a line in down the right and along the bottom from memory it never shows.
    bool exact_edges{};
    // It streams its sprites through one texture it rewrites between draws (SNK's 2D engine: SVC Chaos, The King of
    // Fighters): a CPU write over a texture recorded draws read keeps its bytes for them (NVxx
    // core::keep_texture_versions) instead of handing the draws over. Only its titles take that path.
    bool keep_texture_versions{};
    // It is played by singing or speaking into a microphone: the frontend offers to turn the host's on and plug one in.
    microphone_need microphone{microphone_need::none};
    // A workaround, not the hardware: the renderer's hand-overs on the CPU's thread hold it a millisecond or more at
    // times, and the PIC merges the timer's edges that pass meanwhile, so the kernel's tick count falls behind the
    // TSC. Serious Engine moves its world by a kernel timer and draws between its moves by the TSC, and holds its world
    // still for a frame when the two disagree. With this, each edge a CPU taking interrupts would have taken is
    // delivered after the hold (PIT::advance). It comes out once those hand-overs stay under a millisecond.
    bool clock_edges_owed{};
};
title_quirks quirks_of(u32 title_id);
}
