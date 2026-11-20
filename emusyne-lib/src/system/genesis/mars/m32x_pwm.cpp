#include "m32x_pwm.h"

namespace genesis {

u16 M32X_PWM::read_reg(u32 off, u16 old) const
{
    switch (off) {
        case 0x00: return ctrl.u | (mono_flag ? 0x10 : 0);
        case 0x02: return cycle;
        case 0x04: return (l_full() ? 0x8000 : 0) | (l_empty() ? 0x4000 : 0)
                         | (lch & 0x0FFF);
        case 0x06: return (r_full() ? 0x8000 : 0) | (r_empty() ? 0x4000 : 0)
                         | (rch & 0x0FFF);
        case 0x08:
            return ((l_full() || r_full()) ? 0x8000 : 0)
                 | ((l_empty() && r_empty()) ? 0x4000 : 0)
                 | (mono & 0x0FFF);
        default: break;
    }
    return old;
}

void M32X_PWM::write_reg(u32 off, u16 val)
{
    switch (off) {
        case 0x00: ctrl.u = val & 0x0F8F; break;
        case 0x02: cycle = val & 0x0FFF; break;
        case 0x04: push_l(val); mono_flag = false; break;
        case 0x06: push_r(val); mono_flag = false; break;
        case 0x08: push_mono(val); mono_flag = true; break;
        default: break;
    }
}

} // namespace genesis
