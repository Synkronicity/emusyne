#pragma once
#include "helpers/int.h"

namespace AC97 {
struct codec {
    virtual ~codec() = default;
    virtual void reset() = 0;
    virtual bool read(u8 index, u16 &value) const = 0;
    virtual bool write(u8 index, u16 value) = 0;
};
// Xbox's DAC has vendor identification but no PC mixer/power registers.
struct wm9709 final : codec {
    void reset() override {}
    bool read(u8 index, u16 &value) const override {
        if (index == 0x7c) { value = 0x574d; return true; }
        if (index == 0x7e) { value = 0x4c09; return true; }
        return false;
    }

    bool write(u8 index, u16) override {
        return index != 0x5a; // undocumented factory test mode
    }
};
}
