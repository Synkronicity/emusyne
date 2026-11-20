#include "head_tracking.h"

namespace head_tracking {
const char *describe(state s)
{
    switch (s) {
    case state::off: return "head tracking off";
    case state::unsupported: return "no headphone motion on this system (macOS 14 or later on Apple silicon)";
    case state::no_bundle:
        return "head tracking needs Emusyne started as its app bundle, with NSMotionUsageDescription in its "
               "Info.plist";
    case state::not_launched:
        return "head tracking needs Emusyne.app started from the Finder, the Dock or open (macOS refuses a "
               "start from a terminal or a debugger)";
    case state::denied:
        return "Motion & Fitness access is off for Emusyne: turn it on in System Settings > Privacy & Security > "
               "Motion & Fitness, then restart Emusyne";
    case state::not_headphones: return "the sound goes to speakers: no head to track";
    case state::waiting: return "waiting for head motion from the headphones";
    case state::tracking: return "tracking the head";
    }
    return "";
}

#if !defined(__APPLE__)
void acquire() {}
void release() {}
void set_enabled(bool) {}
bool wanted() { return false; }
void recenter() {}
state status() { return state::unsupported; }
#endif
}
