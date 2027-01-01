#pragma once
#include <atomic>
#include <string>

// The app ended from outside: a signal (SIGTERM, SIGHUP, SIGINT: a system's shutdown, a terminal's Ctrl+C, Steam's Game Mode as
// it exits a game, which may kill the process a second or two later) or its display gone. The disks the machine writes are put
// whole on the host's disk first (save_open_disks), before the quit goes its way through the machine's teardown.
namespace exit_signals {
// Before SDL_Init: SDL takes over only signals nobody has. Not Android's or Windows's.
void start();
// The app leaves in order from here on (its teardown closes the disks); until then an asked-for quit has a time limit.
extern std::atomic<bool> leaving_in_order;
// A signal has told the app to end: its quit is not a player's, and no question may hold it back (the time limit runs).
extern std::atomic<bool> told_to_end;
// The running game's mark ("" for none), a file that says it has not ended well: gone once the disks are saved on one of the ways out
// above, where the app may never get to its orderly end (its display gone first).
void remove_once_saved(std::string path);
// After the machine's teardown: a saving under way holds its disk open past it, and the process must not end under that.
void wait_for_saving();
// The disks saved on a thread of its own, waited for that long: the caller may be inside anything.
void save_disks_within(unsigned ms, const char *why);
}
