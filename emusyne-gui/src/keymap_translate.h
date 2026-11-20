//
// Created by . on 8/4/24.
//

#ifndef EMUSYNE_EMUS_KEYMAP_TRANSLATE_H
#define EMUSYNE_EMUS_KEYMAP_TRANSLATE_H

#define IMGUI_DISABLE_OBSOLETE_KEYIO
#include "../vendor/myimgui/imgui.h"
#include "helpers/physical_io.h"
#include "helpers/enums.h"

enum ImGuiKey jk_to_imgui_gp(enum JKEYS key_id);
enum ImGuiKey jk_to_imgui(enum JKEYS key_id);
// SDL_Scancode 0 = unknown. The DC keyboard: physical-position-based like a real USB keyboard.
i32 jk_to_sdl_scancode(enum JKEYS key_id);
enum JKEYS dbcid_to_default(enum JKEYS key_id);

i32 jk_to_sdl_gp_button(enum JKEYS key_id);
i32 jk_to_sdl_gp_button_sys(jsm::systems sys, enum JKEYS key_id);
i32 jk_to_sdl_gp_trigger_axis(enum JKEYS key_id);

#endif //EMUSYNE_EMUS_KEYMAP_TRANSLATE_H
