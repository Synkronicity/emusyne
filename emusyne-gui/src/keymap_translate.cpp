#include <cstdio>
#include <stdlib.h> // abort()
#include <SDL3/SDL.h>

#include "keymap_translate.h"

i32 jk_to_sdl_gp_button(enum JKEYS key_id) {
    switch (key_id) {
        case DBCID_co_start: return SDL_GAMEPAD_BUTTON_START;
        case DBCID_co_select: return SDL_GAMEPAD_BUTTON_BACK;
        case DBCID_co_up: return SDL_GAMEPAD_BUTTON_DPAD_UP;
        case DBCID_co_down: return SDL_GAMEPAD_BUTTON_DPAD_DOWN;
        case DBCID_co_left: return SDL_GAMEPAD_BUTTON_DPAD_LEFT;
        case DBCID_co_right: return SDL_GAMEPAD_BUTTON_DPAD_RIGHT;
        case DBCID_co_fire1: return SDL_GAMEPAD_BUTTON_SOUTH;
        case DBCID_co_fire2: return SDL_GAMEPAD_BUTTON_EAST;
        case DBCID_co_fire3: return SDL_GAMEPAD_BUTTON_NORTH;
        case DBCID_co_fire4: return SDL_GAMEPAD_BUTTON_WEST;
        case DBCID_co_fire5: return SDL_GAMEPAD_BUTTON_NORTH;
        case DBCID_co_fire6: return SDL_GAMEPAD_BUTTON_WEST; // BAD
        case DBCID_co_face_north: return SDL_GAMEPAD_BUTTON_NORTH;
        case DBCID_co_face_east: return SDL_GAMEPAD_BUTTON_EAST;
        case DBCID_co_face_south: return SDL_GAMEPAD_BUTTON_SOUTH;
        case DBCID_co_face_west: return SDL_GAMEPAD_BUTTON_WEST;
        case DBCID_co_shoulder_left: return SDL_GAMEPAD_BUTTON_LEFT_SHOULDER;
        case DBCID_co_shoulder_right: return SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER;
        case DBCID_co_stick_left: return SDL_GAMEPAD_BUTTON_LEFT_STICK;
        case DBCID_co_stick_right: return SDL_GAMEPAD_BUTTON_RIGHT_STICK;
        default: return -1;
    }
}

i32 jk_to_sdl_gp_button_sys(jsm::systems sys, enum JKEYS key_id) {
    switch (sys) {
        // 2-button Nintendo: A=right, B=bottom.
        case jsm::systems::NES:
        case jsm::systems::NES_PAL:
        case jsm::systems::DMG:
        case jsm::systems::GBC:
            if (key_id == DBCID_co_fire1) return SDL_GAMEPAD_BUTTON_EAST; // A
            if (key_id == DBCID_co_fire2) return SDL_GAMEPAD_BUTTON_SOUTH; // B
            break;
        case jsm::systems::GBA:
            if (key_id == DBCID_co_fire2) return SDL_GAMEPAD_BUTTON_EAST; // A
            if (key_id == DBCID_co_fire1) return SDL_GAMEPAD_BUTTON_SOUTH; // B
            break;

        // Nintendo diamond: X=top, Y=left, A=right, B=bottom.
        case jsm::systems::SNES:
        case jsm::systems::SNES_PAL:
            if (key_id == DBCID_co_fire1) return SDL_GAMEPAD_BUTTON_EAST; // A
            if (key_id == DBCID_co_fire2) return SDL_GAMEPAD_BUTTON_SOUTH; // B
            if (key_id == DBCID_co_fire3) return SDL_GAMEPAD_BUTTON_NORTH; // X
            if (key_id == DBCID_co_fire4) return SDL_GAMEPAD_BUTTON_WEST; // Y
            break;
        case jsm::systems::NDS:
            if (key_id == DBCID_co_fire2) return SDL_GAMEPAD_BUTTON_EAST; // A
            if (key_id == DBCID_co_fire1) return SDL_GAMEPAD_BUTTON_SOUTH; // B
            if (key_id == DBCID_co_fire3) return SDL_GAMEPAD_BUTTON_NORTH; // X
            if (key_id == DBCID_co_fire4) return SDL_GAMEPAD_BUTTON_WEST; // Y
            break;

        case jsm::systems::GENESIS_USA:
        case jsm::systems::GENESIS_JAP:
        case jsm::systems::MEGADRIVE_PAL:
        case jsm::systems::SEGA_32X:
        case jsm::systems::MEGADRIVE_PAL_32X:
            if (key_id == DBCID_co_fire1) return SDL_GAMEPAD_BUTTON_WEST; // A
            if (key_id == DBCID_co_fire2) return SDL_GAMEPAD_BUTTON_SOUTH; // B
            if (key_id == DBCID_co_fire3) return SDL_GAMEPAD_BUTTON_EAST; // C
            if (key_id == DBCID_co_fire5) return SDL_GAMEPAD_BUTTON_NORTH; // Y
            if (key_id == DBCID_co_fire4) return SDL_GAMEPAD_BUTTON_LEFT_SHOULDER; // X
            if (key_id == DBCID_co_fire6) return SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER; // Z
            break;

        // PS1: triangle(top) circle(right) cross(bottom) square(left).
        case jsm::systems::PS1:
        case jsm::systems::PS1_PAL:
            if (key_id == DBCID_co_fire1) return SDL_GAMEPAD_BUTTON_WEST; // square
            if (key_id == DBCID_co_fire2) return SDL_GAMEPAD_BUTTON_SOUTH; // cross
            if (key_id == DBCID_co_fire4) return SDL_GAMEPAD_BUTTON_NORTH; // triangle
            if (key_id == DBCID_co_fire5) return SDL_GAMEPAD_BUTTON_EAST; // circle
            break;

        // Neo Geo: A(left) B(bottom) C(top) D(right) -- per the SNK pad layout.
        case jsm::systems::NEOGEO_AES:
        case jsm::systems::NEOGEO_MVS:
            if (key_id == DBCID_co_fire1) return SDL_GAMEPAD_BUTTON_WEST; // A
            if (key_id == DBCID_co_fire2) return SDL_GAMEPAD_BUTTON_SOUTH; // B
            if (key_id == DBCID_co_fire3) return SDL_GAMEPAD_BUTTON_NORTH; // C
            if (key_id == DBCID_co_fire4) return SDL_GAMEPAD_BUTTON_EAST; // D
            break;

        // Xbox: the Duke lacks bumpers; its triggers are the analog L and R.
        case jsm::systems::XBOX:
            if (key_id == DBCID_co_fire5) return SDL_GAMEPAD_BUTTON_LEFT_SHOULDER; // White
            if (key_id == DBCID_co_fire6) return SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER; // Black
            break;

        // Xbox 360: its Guide button is the controller's fire1 (xbox360_controller.cpp), which the
        // common mapping puts on the pad's south button, A's (A opened the Guide, 2026-12-09).
        case jsm::systems::XBOX360:
            if (key_id == DBCID_co_fire1) return SDL_GAMEPAD_BUTTON_GUIDE;
            break;

        default:
            break;
    }
    return jk_to_sdl_gp_button(key_id);
}

i32 jk_to_sdl_gp_trigger_axis(enum JKEYS key_id) {
    switch (key_id) {
        case DBCID_co_shoulder_left2: return SDL_GAMEPAD_AXIS_LEFT_TRIGGER;
        case DBCID_co_shoulder_right2: return SDL_GAMEPAD_AXIS_RIGHT_TRIGGER;
        default: return -1;
    }
}

enum ImGuiKey jk_to_imgui_gp(enum JKEYS key_id) {
    switch (key_id) {
        case DBCID_co_start:
            return ImGuiKey_GamepadStart;
        case DBCID_co_select:
            return ImGuiKey_GamepadBack;
        case DBCID_co_up:
            return ImGuiKey_GamepadDpadUp;
        case DBCID_co_down:
            return ImGuiKey_GamepadDpadDown;
        case DBCID_co_left:
            return ImGuiKey_GamepadDpadLeft;
        case DBCID_co_right:
            return ImGuiKey_GamepadDpadRight;
        case DBCID_co_fire1:
            return ImGuiKey_GamepadFaceDown;
        case DBCID_co_fire2:
            return ImGuiKey_GamepadFaceRight;
        case DBCID_co_fire3:
            return ImGuiKey_GamepadFaceUp;
        case DBCID_co_fire4:
            return ImGuiKey_GamepadFaceLeft;
        case DBCID_co_fire5: // BAD
            return ImGuiKey_GamepadFaceUp;
        case DBCID_co_fire6: // BAD
            return ImGuiKey_GamepadFaceLeft;
        case DBCID_co_face_north:
            return ImGuiKey_GamepadFaceUp;
        case DBCID_co_face_east:
            return ImGuiKey_GamepadFaceRight;
        case DBCID_co_face_south:
            return ImGuiKey_GamepadFaceDown;
        case DBCID_co_face_west:
            return ImGuiKey_GamepadFaceLeft;
        case DBCID_co_shoulder_right:
            return ImGuiKey_GamepadR1;
        case DBCID_co_shoulder_left:
            return ImGuiKey_GamepadL1;
        case DBCID_co_shoulder_right2:
            return ImGuiKey_GamepadR2;
        case DBCID_co_shoulder_left2:
            return ImGuiKey_GamepadL2;
        case DBCID_co_stick_left:
            return ImGuiKey_GamepadL3;
        case DBCID_co_stick_right:
            return ImGuiKey_GamepadR3;
        default:
            NOGOHERE;
    }
}

enum ImGuiKey jk_to_imgui(enum JKEYS key_id) {
    switch (dbcid_to_default(key_id)) {
        case JK_0:
            return ImGuiKey_0;
        case JK_1:
            return ImGuiKey_1;
        case JK_2:
            return ImGuiKey_2;
        case JK_3:
            return ImGuiKey_3;
        case JK_4:
            return ImGuiKey_4;
        case JK_5:
            return ImGuiKey_5;
        case JK_6:
            return ImGuiKey_6;
        case JK_7:
            return ImGuiKey_7;
        case JK_8:
            return ImGuiKey_8;
        case JK_9:
            return ImGuiKey_9;
        case JK_Q:
            return ImGuiKey_Q;
        case JK_W:
            return ImGuiKey_W;
        case JK_E:
            return ImGuiKey_E;
        case JK_R:
            return ImGuiKey_R;
        case JK_T:
            return ImGuiKey_T;
        case JK_P:
            return ImGuiKey_P;
        case JK_O:
            return ImGuiKey_O;
        case JK_I:
            return ImGuiKey_I;
        case JK_U:
            return ImGuiKey_U;
        case JK_Y:
            return ImGuiKey_Y;
        case JK_A:
            return ImGuiKey_A;
        case JK_S:
            return ImGuiKey_S;
        case JK_D:
            return ImGuiKey_D;
        case JK_F:
            return ImGuiKey_F;
        case JK_G:
            return ImGuiKey_G;
        case JK_L:
            return ImGuiKey_L;
        case JK_K:
            return ImGuiKey_K;
        case JK_J:
            return ImGuiKey_J;
        case JK_H:
            return ImGuiKey_H;
        case JK_Z:
            return ImGuiKey_Z;
        case JK_X:
            return ImGuiKey_X;
        case JK_C:
            return ImGuiKey_C;
        case JK_V:
            return ImGuiKey_V;
        case JK_M:
            return ImGuiKey_M;
        case JK_N:
            return ImGuiKey_N;
        case JK_B:
            return ImGuiKey_B;
        case JK_F1:
            return ImGuiKey_F1;
        case JK_F2:
            return ImGuiKey_F2;
        case JK_F3:
            return ImGuiKey_F3;
        case JK_F4:
            return ImGuiKey_F4;
        case JK_F5:
            return ImGuiKey_F5;
        case JK_F6:
            return ImGuiKey_F6;
        case JK_F7:
            return ImGuiKey_F7;
        case JK_F8:
            return ImGuiKey_F8;
        case JK_F9:
            return ImGuiKey_F9;
        case JK_F10:
            return ImGuiKey_F10;
        case JK_F11:
            return ImGuiKey_F11;
        case JK_F12:
            return ImGuiKey_F12;
        case JK_QUOTE:
            return ImGuiKey_Apostrophe;
        case JK_ENTER:
            return ImGuiKey_Enter;
        case JK_UP:
            return ImGuiKey_UpArrow;
        case JK_DOWN:
            return ImGuiKey_DownArrow;
        case JK_LEFT:
            return ImGuiKey_LeftArrow;
        case JK_RIGHT:
            return ImGuiKey_RightArrow;
        case JK_TAB:
            return ImGuiKey_Tab;
        case JK_TILDE:
            return ImGuiKey_GraveAccent;
        case JK_BACKSPACE:
            return ImGuiKey_Backspace;
        case JK_CAPS:
            return ImGuiKey_CapsLock;
        case JK_SPACE:
            return ImGuiKey_Space;
        case JK_SHIFT:
            return ImGuiKey_LeftShift;
        case JK_RSHIFT:
            return ImGuiKey_RightShift;
        case JK_OPTION:
            return ImGuiKey_LeftAlt;
        case JK_CMD:
            return ImGuiKey_LeftSuper;
        case JK_MINUS:
            return ImGuiKey_Minus;
        case JK_EQUALS:
            return ImGuiKey_Equal;
        case JK_SQUARE_BRACKET_LEFT:
            return ImGuiKey_LeftBracket;
        case JK_SQUARE_BRACKET_RIGHT:
            return ImGuiKey_RightBracket;
        case JK_COMMA:
            return ImGuiKey_Comma;
        case JK_SEMICOLON:
            return ImGuiKey_Semicolon;
        case JK_APOSTROPHE:
            return ImGuiKey_Apostrophe;
        case JK_SLASH_FW:
            return ImGuiKey_Slash;
        case JK_SLASH_BW:
            return ImGuiKey_Backslash;
        case JK_DOT:
            return ImGuiKey_Period;
        case JK_NUM0:
            return ImGuiKey_Keypad0;
        case JK_NUM1:
            return ImGuiKey_Keypad1;
        case JK_NUM2:
            return ImGuiKey_Keypad2;
        case JK_NUM3:
            return ImGuiKey_Keypad3;
        case JK_NUM4:
            return ImGuiKey_Keypad4;
        case JK_NUM5:
            return ImGuiKey_Keypad5;
        case JK_NUM6:
            return ImGuiKey_Keypad6;
        case JK_NUM7:
            return ImGuiKey_Keypad7;
        case JK_NUM8:
            return ImGuiKey_Keypad8;
        case JK_NUM9:
            return ImGuiKey_Keypad9;
        case JK_NUM_ENTER:
            return ImGuiKey_KeypadEnter;
        case JK_NUM_DOT:
            return ImGuiKey_KeypadDecimal;
        case JK_NUM_PLUS:
            return ImGuiKey_KeypadAdd;
        case JK_NUM_MINUS:
            return ImGuiKey_KeypadSubtract;
        case JK_NUM_DIVIDE:
            return ImGuiKey_KeypadDivide;
        case JK_NUM_STAR:
            return ImGuiKey_KeypadMultiply;
        case JK_NUM_LOCK:
            return ImGuiKey_NumLock;
        case JK_PGUP:
            return ImGuiKey_PageUp;
        case JK_PGDN:
            return ImGuiKey_PageDown;
        case JK_DEL:
            return ImGuiKey_Delete;
        case JK_NUM_CLEAR:
            return ImGuiKey_KeypadEqual;
        case JK_NONE:
            return ImGuiKey_None;
        case JK_ESC:
            return ImGuiKey_Escape;
        case JK_CTRL:
            return ImGuiKey_LeftCtrl;
        default:
            break;
    }
    printf("\nUnknown key attempted usage: %d", key_id);
    return ImGuiKey_None;
}

// A real USB/DC keyboard reports HID codes by physical key position, not by the host layout's
// translated symbol. ImGui's SDL3 backend maps letters via `switch(keycode)`, which is
// layout-dependent.
i32 jk_to_sdl_scancode(enum JKEYS key_id) {
    switch (key_id) {
        case JK_A: return SDL_SCANCODE_A; case JK_B: return SDL_SCANCODE_B; case JK_C: return SDL_SCANCODE_C;
        case JK_D: return SDL_SCANCODE_D; case JK_E: return SDL_SCANCODE_E; case JK_F: return SDL_SCANCODE_F;
        case JK_G: return SDL_SCANCODE_G; case JK_H: return SDL_SCANCODE_H; case JK_I: return SDL_SCANCODE_I;
        case JK_J: return SDL_SCANCODE_J; case JK_K: return SDL_SCANCODE_K; case JK_L: return SDL_SCANCODE_L;
        case JK_M: return SDL_SCANCODE_M; case JK_N: return SDL_SCANCODE_N; case JK_O: return SDL_SCANCODE_O;
        case JK_P: return SDL_SCANCODE_P; case JK_Q: return SDL_SCANCODE_Q; case JK_R: return SDL_SCANCODE_R;
        case JK_S: return SDL_SCANCODE_S; case JK_T: return SDL_SCANCODE_T; case JK_U: return SDL_SCANCODE_U;
        case JK_V: return SDL_SCANCODE_V; case JK_W: return SDL_SCANCODE_W; case JK_X: return SDL_SCANCODE_X;
        case JK_Y: return SDL_SCANCODE_Y; case JK_Z: return SDL_SCANCODE_Z;
        case JK_1: return SDL_SCANCODE_1; case JK_2: return SDL_SCANCODE_2; case JK_3: return SDL_SCANCODE_3;
        case JK_4: return SDL_SCANCODE_4; case JK_5: return SDL_SCANCODE_5; case JK_6: return SDL_SCANCODE_6;
        case JK_7: return SDL_SCANCODE_7; case JK_8: return SDL_SCANCODE_8; case JK_9: return SDL_SCANCODE_9;
        case JK_0: return SDL_SCANCODE_0;
        case JK_ENTER: return SDL_SCANCODE_RETURN; case JK_ESC: return SDL_SCANCODE_ESCAPE;
        case JK_BACKSPACE: return SDL_SCANCODE_BACKSPACE; case JK_TAB: return SDL_SCANCODE_TAB;
        case JK_SPACE: return SDL_SCANCODE_SPACE;
        case JK_MINUS: return SDL_SCANCODE_MINUS; case JK_EQUALS: return SDL_SCANCODE_EQUALS;
        case JK_SQUARE_BRACKET_LEFT: return SDL_SCANCODE_LEFTBRACKET;
        case JK_SQUARE_BRACKET_RIGHT: return SDL_SCANCODE_RIGHTBRACKET;
        case JK_SLASH_BW: return SDL_SCANCODE_BACKSLASH; case JK_SEMICOLON: return SDL_SCANCODE_SEMICOLON;
        case JK_APOSTROPHE: return SDL_SCANCODE_APOSTROPHE; case JK_TILDE: return SDL_SCANCODE_GRAVE;
        case JK_COMMA: return SDL_SCANCODE_COMMA; case JK_DOT: return SDL_SCANCODE_PERIOD;
        case JK_SLASH_FW: return SDL_SCANCODE_SLASH; case JK_CAPS: return SDL_SCANCODE_CAPSLOCK;
        case JK_F1: return SDL_SCANCODE_F1; case JK_F2: return SDL_SCANCODE_F2; case JK_F3: return SDL_SCANCODE_F3;
        case JK_F4: return SDL_SCANCODE_F4; case JK_F5: return SDL_SCANCODE_F5; case JK_F6: return SDL_SCANCODE_F6;
        case JK_F7: return SDL_SCANCODE_F7; case JK_F8: return SDL_SCANCODE_F8;
        case JK_F9: return SDL_SCANCODE_F9; case JK_F10: return SDL_SCANCODE_F10;
        case JK_F11: return SDL_SCANCODE_F11; case JK_F12: return SDL_SCANCODE_F12;
        case JK_RIGHT: return SDL_SCANCODE_RIGHT; case JK_LEFT: return SDL_SCANCODE_LEFT;
        case JK_DOWN: return SDL_SCANCODE_DOWN; case JK_UP: return SDL_SCANCODE_UP;
        case JK_NUM_LOCK: return SDL_SCANCODE_NUMLOCKCLEAR; case JK_NUM_DIVIDE: return SDL_SCANCODE_KP_DIVIDE;
        case JK_PGUP: return SDL_SCANCODE_PAGEUP; case JK_PGDN: return SDL_SCANCODE_PAGEDOWN;
        case JK_DEL: return SDL_SCANCODE_DELETE;
        case JK_NUM_STAR: return SDL_SCANCODE_KP_MULTIPLY; case JK_NUM_MINUS: return SDL_SCANCODE_KP_MINUS;
        case JK_NUM_PLUS: return SDL_SCANCODE_KP_PLUS; case JK_NUM_ENTER: return SDL_SCANCODE_KP_ENTER;
        case JK_NUM1: return SDL_SCANCODE_KP_1; case JK_NUM2: return SDL_SCANCODE_KP_2;
        case JK_NUM3: return SDL_SCANCODE_KP_3; case JK_NUM4: return SDL_SCANCODE_KP_4;
        case JK_NUM5: return SDL_SCANCODE_KP_5; case JK_NUM6: return SDL_SCANCODE_KP_6;
        case JK_NUM7: return SDL_SCANCODE_KP_7; case JK_NUM8: return SDL_SCANCODE_KP_8;
        case JK_NUM9: return SDL_SCANCODE_KP_9; case JK_NUM0: return SDL_SCANCODE_KP_0;
        case JK_NUM_DOT: return SDL_SCANCODE_KP_PERIOD;
        case JK_CTRL: return SDL_SCANCODE_LCTRL; case JK_SHIFT: return SDL_SCANCODE_LSHIFT;
        case JK_OPTION: return SDL_SCANCODE_LALT; case JK_CMD: return SDL_SCANCODE_LGUI;
        case JK_RSHIFT: return SDL_SCANCODE_RSHIFT;
        default: return SDL_SCANCODE_UNKNOWN;
    }
}

enum JKEYS dbcid_to_default(enum JKEYS key_id)
{
    if (key_id == DBCID_co_stick_left || key_id == DBCID_co_stick_right) return JK_NONE;
    if ((key_id < DBCID_begin) || (key_id > DBCID_end)) return key_id;
    switch (key_id) {
        case DBCID_co_up: return JK_UP;
        case DBCID_co_down: return JK_DOWN;
        case DBCID_co_left: return JK_LEFT;
        case DBCID_co_right: return JK_RIGHT;
        case DBCID_co_fire1: return JK_Z;
        case DBCID_co_fire2: return JK_X;
        case DBCID_co_fire3: return JK_A;
        case DBCID_co_fire4: return JK_S;
        case DBCID_co_fire5: return JK_S;
        case DBCID_co_fire6: return JK_D;
        case DBCID_co_face_north: return JK_A;
        case DBCID_co_face_east: return JK_S;
        case DBCID_co_face_south: return JK_X;
        case DBCID_co_face_west: return JK_Z;
        case DBCID_co_shoulder_left: return JK_Q;
        case DBCID_co_shoulder_right: return JK_W;
        case DBCID_co_shoulder_left2: return JK_Q;
        case DBCID_co_shoulder_right2: return JK_W;
        case DBCID_co_start: return JK_ENTER;
        case DBCID_co_select: return JK_TAB;
        case DBCID_ch_power: return JK_Q;
        case DBCID_ch_pause: return JK_W;
        case DBCID_ch_reset: return JK_E;
        case DBCID_ch_diff_left: return JK_B;
        case DBCID_ch_diff_right: return JK_N;
        case DBCID_ch_color: return JK_C;
        case DBCID_ch_game_select: return JK_M;
        default:
            return key_id;
    }
}
