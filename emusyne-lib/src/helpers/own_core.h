#pragma once

#include <condition_variable>
#include <mutex>
#include <string>
#include <thread>

// A processor core kept for one thread of this process, by name, while it is the busiest of them: the process's others use the
// other cores then. Two threads of a core share its caches and its units, and a thread whose every step waits for memory loses a
// sixth of its speed to a neighbour that is itself waited for by nobody. On a Steam Deck (four cores, 15 W) with the Xbox 360's
// command processor so: Red Dead Redemption's town 21-22 pictures a second, 26-27 with its core to itself; Saints Row: Gat
// out of Hell 4 to 5% more.
//
// Linux, on processors of three to six cores of two threads each, the whole of it this process's to use (fewer: nothing to
// give away; more: the scheduler finds an empty core by itself). Elsewhere nothing.
class own_core {
public:
    ~own_core() { stop(); }
    // `name`: the thread's as the host has it, its first characters. Where none of that name runs, nothing.
    // EMUSYNE_OWN_CORE=0: never; =1: as long as it runs, however busy.
    void start(std::string name);
    void stop();

private:
    std::thread thread;
    std::mutex lock;
    std::condition_variable wake;
    bool quit{};
};
