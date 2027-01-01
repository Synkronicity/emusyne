#pragma once
// What the machine does for one game alone: one table, a row a title (titles[], xbox360_titles.cpp), as the original Xbox's
// (xbox_titles.h). By the title ID default.xex carries.
#include <span>

#include "helpers/int.h"

namespace XBOX360 {

// Words of a game's code, written in RAM before its page first runs, never on the disc: `was` as the disc has them, `now` as many.
// An address is the game's own (a virtual one).
struct code_site {
    u32 address;
    std::span<const u32> was, now;
};
// A mistake of the game's own mended, not an improvement of it: one a console can show too, or one that shows here because the game
// waits less here. All of its sites or none: only where each holds the disc's words, so another version of the game is left alone.
// The sites of one fix lie in one 4 KB page.
struct title_fix {
    const char *what;
    std::span<const code_site> sites;
};

struct title_quirks {
    // The DVD's timing it needs (2 realistic); -1: the option's.
    i8 drive_timing{-1};
    // The hard disk's time for each command, in microseconds; 0: none, every command done at once.
    u16 disk_us{};
    // A game that never flips, each picture drawn straight into the one on screen, and waits for no vertical blank: 1, no more
    // pictures than blanks, unless the player chose otherwise ("Frame limit", core::frame_limit). 0: as many as it draws.
    u8 pictures_a_vblank{};
    std::span<const title_fix> fixes;
};
title_quirks quirks_of(u32 title_id);

} // namespace XBOX360
