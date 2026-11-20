#pragma once
#include "helpers/int.h"

namespace genesis {
namespace VDP { struct core; }

struct M32X_VDP {
    union {
        struct {
            u16 mode : 2;
            u16 : 4;
            u16 line240 : 1;
            u16 pri : 1;
            u16 : 7;
            u16 pal : 1;
        };
        u16 u{};
    } bitmap_mode{};

    u16 screen_shift{};
    u16 autofill_len{};
    u16 autofill_addr{};
    u16 autofill_data{};

    u16 frame_ctrl{};
    u8 fb_display{};
    u8 fs_pending{};

    const VDP::core *md_vdp{}; // HBLK follows the MD VDP's H blank

    u16 cram[256]{};

    void reset();

    [[nodiscard]] u32 autofill(u8 *back);
    void composite_line(const u8 *display, u16 *md_line, u32 line, bool h40) const;

    [[nodiscard]] u16 reg_read(u32 offset, u16 old, bool ext_busy) const;
    bool reg_write(u32 offset, u16 val, u16 mask);

    [[nodiscard]] u32 cur_mode() const { return bitmap_mode.mode; }
};

}
