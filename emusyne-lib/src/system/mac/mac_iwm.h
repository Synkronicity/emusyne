#pragma once

#include "component/misc/apple_iwm/apple_iwm.h"
#include "component/floppy/mac_floppy.h"
#include "mac.h"

namespace mac {

struct core;

static u32 mac_iwm_num_drives(variants variant)
{
    switch (variant) {
        case mac128k:
        case mac512k:
            return 1;
        case macplus_1mb:
        case powerbook100:
            return 2;
        default:
            NOGOHERE;
    }
    return 0;
}

struct IWM : APPLE_IWM::IWM<APPLE_IWM::mac, core, floppy::mac::DISC> {
    variants variant;

    IWM(core *parent, variants variant_in) :
        APPLE_IWM::IWM<APPLE_IWM::mac, core, floppy::mac::DISC>(parent, mac_iwm_num_drives(variant_in)),
        variant(variant_in)
    {
        // All the compact Macs drive the spindle from the sound buffer's PWM channel (the default
        // for kind==mac), including the Plus -- letting the drive pick its own speed instead left
        // the ROM's calibration walking tracks forever, never settling. What IS different about the
        // Plus is the mechanism: an 800K double-sided drive, and /SIDES is a drive capability line
        // the ROM uses to identify it, so it must read double-sided regardless of the loaded disk.
        // The Plus ships the plain 800K mechanism: it is double-sided AND it regulates its own
        // zoned-CLV speed per cylinder (the PWM-controlled drive is the 400K/128K-512K one). Under
        // software PWM the reachable speed tops out short of the inner zone's 590 RPM, so track 0
        // read fine while the innermost tracks delivered ~0 bytes and the driver retried forever.
        // The SE FDHD's SuperDrive is double-sided and self-regulating just like the Plus's
        // 800K mechanism (it adds MFM on top, which the GCR path does not care about).
        if (variant_in == macplus_1mb || variant_in == powerbook100) {
            for (auto &d : drive) {
                d.drive_is_double_sided = true;
                d.drive_sets_own_speed = true;
            }
        }
    }
};

}
