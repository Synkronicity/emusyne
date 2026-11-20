#include <cstring>
#include "c64_keyboard.h"

constexpr u32 C64_keyboard_keymap[64] = {JK_BACKSPACE, JK_ENTER, JK_RIGHT, JK_F7, JK_F1, JK_F3, JK_F5, JK_DOWN, JK_3,
    JK_W, JK_A, JK_4, JK_Z, JK_S, JK_E, JK_SHIFT, JK_5, JK_R, JK_D, JK_6, JK_C, JK_F, JK_T, JK_X, JK_7, JK_Y, JK_G,
    JK_8, JK_B, JK_H, JK_U, JK_V, JK_9, JK_I, JK_J, JK_0, JK_M, JK_K, JK_O, JK_N, JK_NUM_PLUS, JK_P, JK_L, JK_MINUS,
    JK_DOT, JK_SEMICOLON, JK_SQUARE_BRACKET_LEFT, JK_COMMA, JK_SQUARE_BRACKET_RIGHT, JK_NUM_STAR, JK_APOSTROPHE,
    JK_NUM_CLEAR, JK_RSHIFT, JK_EQUALS, JK_UP, JK_SLASH_FW, JK_1, JK_LEFT, JK_CTRL, JK_2, JK_SPACE, JK_CMD, JK_Q,
    JK_ESC};

namespace C64 {

void KEYBOARD::setup() {
    new_data = true;
    last_out = 0xff;
    pio.init(HID_KEYBOARD, false, false, true, true);
    pio.id = 0;
    pio.connected = true;
    pio.enabled = true;

    JSM_KEYBOARD &kbd = pio.keyboard;
    kbd.num_keys = 64;

    for (u32 i = 0; i < kbd.num_keys; i++) {
        kbd.key_defs[i] = static_cast<JKEYS>(C64_keyboard_keymap[i]);
    }
}

u8 KEYBOARD::read_cols(u8 val) {
    val ^= 0xFF;
    if ((last_val == val) && !new_data) return last_out;
    //printf("\nACTUAL READ COLS %02x", val);
    new_data = false;
    u8 out = 0;
    last_val = val;
    for (u32 i = 0; i < 8; i++) {
        if (val & (1 << i)) out |= scan_col(i);
    }

    last_out = out ^ 0xFF;
    return last_out;
}

u8 KEYBOARD::scan_col(u32 num) {
    // PRA is writing...
    //printf("\nSCAN COL %d", num);
    auto &kbd = pio.keyboard;
    u8 out = 0;
    u8 hi3 = num << 3;
    for (u32 i = 0; i < 8; i++) {
        u32 n = hi3 | i;
        if (kbd.key_states[n]) {
            out |= (1 << i);
        }

    }
    return out;
}

}
