#pragma once

#include <string>
#include <cstdio>

#include "helpers/enums.h"

namespace jsm_memcard {

inline const char *core_dir(jsm::systems k) {
    switch (k) {
        case jsm::systems::DREAMCAST: return "dreamcast";
        case jsm::systems::PS1: return "ps1";
        case jsm::systems::XBOX: return "xbox.lle";
        default: return nullptr;
    }
}

inline const char *type_word(jsm::systems k) {
    return k == jsm::systems::DREAMCAST ? "VMU" : k == jsm::systems::XBOX ? "Memory Unit" : "Memcard";
}
inline const char *ext(jsm::systems k) { return k == jsm::systems::DREAMCAST || k == jsm::systems::XBOX ? "bin" : "mcd"; }

inline std::string basename(jsm::systems k, const char *slot_id, const char *scope) {
    char b[600];
    snprintf(b, sizeof b, "%s - %s - %s.%s",
             (scope && scope[0]) ? scope : "System",
             (slot_id && slot_id[0]) ? slot_id : "1",
             type_word(k), ext(k));
    return b;
}

}
