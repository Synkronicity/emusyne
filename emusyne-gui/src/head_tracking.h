#pragma once
// CoreMotion's CMHeadphoneMotionManager on macOS 14+; macOS asks for Motion & Fitness access the
// first time. That needs NSMotionUsageDescription in the app bundle's Info.plist and the bundle
// started by LaunchServices: started from a shell, macOS charges the request to the shell's app,
// which has no such description, and kills Emusyne.
#include "helpers/int.h"

namespace head_tracking {
enum class state : u32 {
    off,
    unsupported,
    no_bundle,
    not_launched,
    denied, // Motion & Fitness access refused (System Settings > Privacy & Security)
    not_headphones,
    waiting,
    tracking,
};

void acquire();
void release();
void set_enabled(bool on);
[[nodiscard]] bool wanted();
void recenter();
[[nodiscard]] state status();
[[nodiscard]] const char *describe(state s);
}
