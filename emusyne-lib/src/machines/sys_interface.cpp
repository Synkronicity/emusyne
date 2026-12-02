#include <cstdio>
#include <cstring>
#include <cstdlib>

#include "helpers/sys_interface.h"
#include "emusyne_build_config.h"
#if EMUSYNE_HAS_CORE(gb)
#include "system/gb/gb.h"
#endif
#if EMUSYNE_HAS_CORE(nes)
#include "system/nes/nes.h"
#endif
#if EMUSYNE_HAS_CORE(nds)
#include "system/nds/nds.h"
#endif
#if EMUSYNE_HAS_CORE(pv1000)
#include "system/pv1000/pv1000.h"
#endif
#if EMUSYNE_HAS_CORE(cosmac_vip)
#include "system/cosmac_vip/cosmac_vip.h"
#endif
#if EMUSYNE_HAS_CORE(snes)
#include "system/snes/snes.h"
#endif
#if EMUSYNE_HAS_CORE(sms_gg)
#include "system/sms_gg/sms_gg.h"
#endif
#if EMUSYNE_HAS_CORE(commodore64)
#include "system/commodore64/commodore64.h"
#endif
#if EMUSYNE_HAS_CORE(dreamcast)
#include "system/dreamcast/dreamcast.h"
#endif
#if EMUSYNE_HAS_CORE(ps1)
#include "system/ps1/ps1.h"
#endif
#if EMUSYNE_HAS_CORE(neogeo)
#include "system/neogeo/neogeo.h"
#endif
#if EMUSYNE_HAS_CORE(ngp)
#include "system/ngp/ngp.h"
#endif
#if EMUSYNE_HAS_CORE(atari2600)
#include "system/atari2600/atari2600.h"
#endif
#if EMUSYNE_HAS_CORE(zxspectrum)
#include "system/zxspectrum/zxspectrum.h"
#endif
#if EMUSYNE_HAS_CORE(genesis)
#include "system/genesis/genesis.h"
#endif
#if EMUSYNE_HAS_CORE(apple2)
#include "system/apple2/apple2.h"
#endif
#if EMUSYNE_HAS_CORE(mac)
#include "system/mac/mac.h"
#endif
#if EMUSYNE_HAS_CORE(pc)
#include "system/pc/pc.h"
#endif
#if EMUSYNE_HAS_CORE(xbox)
#include "system/xbox/xbox.h"
#endif
#if EMUSYNE_HAS_CORE(mac)
#include "system/mac/quadra/quadra.h"
#endif
#include "helpers/debug.h"
#if EMUSYNE_HAS_CORE(gba)
#include "system/gba/gba.h"
#endif
#if EMUSYNE_HAS_CORE(galaksija)
#include "system/galaksija/galaksija.h"
#endif
#if EMUSYNE_HAS_CORE(gb)
#include "system/gb/gb_enums.h"
#endif
#if EMUSYNE_HAS_CORE(tg16)
#include "system/tg16/tg16.h"
#endif
#if EMUSYNE_HAS_CORE(tg16)
#include "system/tg16/tg16_db.h"
#endif
#include "helpers/hardware_session.h"

jsm_system *new_system(jsm::systems which, const system_config &cfg)
{
    fflush(stdout);
    dbg_init();
    jsm_system *out = nullptr;
    switch (which) {
#if EMUSYNE_HAS_CORE(gba)
        case jsm::systems::GBA:
            out = GBA_new();
            break;
#endif
#if EMUSYNE_HAS_CORE(nds)
        case jsm::systems::NDS:
            out = NDS_new();
            break;
#endif
#if EMUSYNE_HAS_CORE(commodore64)
        case jsm::systems::COMMODORE64:
        case jsm::systems::COMMODORE64_PAL:
            out = Commodore64_new(which, cfg.c64_light_pen);
            break;
#endif
#if EMUSYNE_HAS_CORE(snes)
        case jsm::systems::SNES:
        case jsm::systems::SNES_PAL:
            out = SNES_new(which == jsm::systems::SNES_PAL);
            break;
#endif
#if EMUSYNE_HAS_CORE(tg16)
        case jsm::systems::TURBOGRAFX16:
        case jsm::systems::TURBOGRAFX16_CD:
        case jsm::systems::TURBOGRAFX16_ARCADE_CD:
        case jsm::systems::SUPERGRAFX:
            out = TG16_new(which);
            break;
#endif
#if EMUSYNE_HAS_CORE(genesis)
        case jsm::systems::GENESIS_JAP:
        case jsm::systems::GENESIS_USA:
        case jsm::systems::MEGADRIVE_PAL:
        case jsm::systems::SEGA_32X:
        case jsm::systems::MEGADRIVE_PAL_32X:
            out = genesis_new(which);
            break;
#endif
#if EMUSYNE_HAS_CORE(atari2600)
        case jsm::systems::ATARI2600:
        case jsm::systems::ATARI2600_PAL:
            out = atari2600_new(which == jsm::systems::ATARI2600_PAL);
            break;
#endif
#if EMUSYNE_HAS_CORE(gb)
        case jsm::systems::DMG:
            out = GB_new(GB::variants::DMG);
            break;
#endif
#if EMUSYNE_HAS_CORE(gb)
        case jsm::systems::GBC:
            out = GB_new(GB::variants::GBC);
            break;
#endif
#if EMUSYNE_HAS_CORE(xbox)
        case jsm::systems::XBOX:
            out = xbox_new(cfg);
            break;
#endif
#if EMUSYNE_HAS_CORE(pc)
        case jsm::systems::PC386:
        case jsm::systems::PC_EARLY:
            out = pc_new(cfg);
            break;
#endif
#if EMUSYNE_HAS_CORE(mac)
        case jsm::systems::MAC128K:
            out = mac_new(mac::mac128k);
            break;
#endif
#if EMUSYNE_HAS_CORE(mac)
        case jsm::systems::MAC512K:
            out = mac_new(mac::mac512k);
            break;
#endif
#if EMUSYNE_HAS_CORE(mac)
        case jsm::systems::MACPLUS_1MB:
            out = mac_new(mac::macplus_1mb);
            break;
#endif
#if EMUSYNE_HAS_CORE(mac)
        case jsm::systems::POWERBOOK100:
            out = mac_new(mac::powerbook100);
            break;
#endif
#if EMUSYNE_HAS_CORE(mac)
        case jsm::systems::QUADRA700: out = quadra700_new(cfg); break;
#endif
#if EMUSYNE_HAS_CORE(cosmac_vip)
        case jsm::systems::COSMAC_VIP:
            out = VIP_new(cfg);
            break;
#endif
#if EMUSYNE_HAS_CORE(nes)
        case jsm::systems::NES:
            out = NES_new();
            break;
#endif
#if EMUSYNE_HAS_CORE(nes)
        case jsm::systems::NES_PAL:
            out = NES_new(true);
            break;
#endif
#if EMUSYNE_HAS_CORE(pv1000)
        case jsm::systems::CASIO_PV1000:
            out = CASIO_PV1000_new();
            break;
#endif
#if EMUSYNE_HAS_CORE(neogeo)
        case jsm::systems::NEOGEO_AES:
        case jsm::systems::NEOGEO_MVS:
            out = neogeo_new(which);
            break;
#endif
#if EMUSYNE_HAS_CORE(ngp)
        case jsm::systems::NEOGEO_POCKET:
        case jsm::systems::NEOGEO_POCKET_COLOR:
            out = ngp_new(which);
            break;
#endif
#if EMUSYNE_HAS_CORE(ps1)
        case jsm::systems::PS1:
        case jsm::systems::PS1_PAL:
            out = PS1_new(which == jsm::systems::PS1_PAL);
            break;
#endif
#if EMUSYNE_HAS_CORE(sms_gg)
        case jsm::systems::SG1000:
        case jsm::systems::SMS1:
        case jsm::systems::SMS2:
        case jsm::systems::GG:
            out = SMSGG_new(which, jsm::regions::USA);
            break;
#endif
#if EMUSYNE_HAS_CORE(sms_gg)
        case jsm::systems::SG1000_PAL: out = SMSGG_new(jsm::systems::SG1000, jsm::regions::EUROPE); break;
#endif
#if EMUSYNE_HAS_CORE(sms_gg)
        case jsm::systems::SMS1_PAL: out = SMSGG_new(jsm::systems::SMS1, jsm::regions::EUROPE); break;
#endif
#if EMUSYNE_HAS_CORE(sms_gg)
        case jsm::systems::SMS2_PAL: out = SMSGG_new(jsm::systems::SMS2, jsm::regions::EUROPE); break;
#endif
#if EMUSYNE_HAS_CORE(dreamcast)
        case jsm::systems::DREAMCAST:
            out = DC_new();
            break;
#endif
#if EMUSYNE_HAS_CORE(apple2)
        case jsm::systems::APPLEIIe:
            out = apple2_new(cfg);
            break;
#endif
#if EMUSYNE_HAS_CORE(zxspectrum)
        case jsm::systems::ZX_SPECTRUM_48K:
            out = ZXSpectrum_new(ZXSpectrum::variants::spectrum48);
            break;
#endif
#if EMUSYNE_HAS_CORE(galaksija)
        case jsm::systems::GALAKSIJA:
            out = galaksija_new();
            break;
#endif
#if EMUSYNE_HAS_CORE(zxspectrum)
        case jsm::systems::ZX_SPECTRUM_128K:
            out = ZXSpectrum_new(ZXSpectrum::variants::spectrum128);
            break;
#endif
        default:
            break;
    }
    if (!out) {
        printf("new_system: no core for system %d in this build\n", static_cast<i32>(which));
        return nullptr;
    }
    out->kind = which;
    out->describe_io();
    populate_core_options(which, out->options);
    return out;
}

bool jsm_system::populate_hardware_session(emulation_session &session, u64 root_id, session_error &error) {
    error.clear();
    device_instance *root = session.find_device(root_id);
    if (!root || root->object != this || !root->type) {
        error.kind = SEK_invalid_value;
        error.device_id = root_id;
        error.item_id = "hardware_catalog";
        error.message = "catalog root does not match the constructed system";
        return false;
    }

    return true;
}

jsm::systems refine_kind_from_rom(jsm::systems which, const u8 *data, u32 size)
{
#if EMUSYNE_HAS_CORE(tg16)
    if (which == jsm::TURBOGRAFX16 && TG16::rom_is_supergrafx(data, size))
        return jsm::SUPERGRAFX;
#else
#endif
    return which;
}


void populate_core_options(jsm::systems which, std::vector<jsm_core_option> &out)
{
    out.clear();
    const core_mode_description *mode = get_hardware_catalog().find_core_mode(which);
    if (!mode) return;

    for (const core_option_description &description : mode->options) {
        jsm_core_option option;
        snprintf(option.key, sizeof(option.key), "%.*s", static_cast<i32>(description.id.value.size()),
            description.id.value.data());
        snprintf(option.label, sizeof(option.label), "%.*s", static_cast<i32>(description.label.size()),
            description.label.data());
        switch (description.kind) {
            case COK_boolean: option.kind = jsm_core_option::OPTION_BOOL; break;
            case COK_integer:
                option.kind = jsm_core_option::OPTION_INT;
                if (description.has_integer_range) {
                    option.min_value = static_cast<i32>(description.minimum_integer);
                    option.max_value = static_cast<i32>(description.maximum_integer);
                }
                break;
            case COK_choice: option.kind = jsm_core_option::OPTION_ENUM; break;
            case COK_action: option.kind = jsm_core_option::OPTION_BUTTON; break;
        }
        option.value = static_cast<i32>(description.default_integer);
        for (const config_choice_description &choice : description.choices)
            option.add_choice(choice.label.data(), static_cast<i32>(choice.value));
        option.runtime_only = !description.persistent;
        option.construct_only = description.apply_phase == CAP_construct
            || description.apply_phase == CAP_power_on;
        option.record = description.record;
        option.consumer = description.consumer;
        option.apply_phase = description.apply_phase;
        option.description = &description;
        out.push_back(option);
    }

}

i32 core_option_default(jsm::systems which, const char *key, i32 fallback)
{
    const hardware_catalog &catalog = get_hardware_catalog();
    const core_mode_description *mode = catalog.find_core_mode(which);
    if (!mode) return fallback;
    const core_option_description *option = catalog.find_core_option(*mode, {key});
    if (option && option->kind != COK_action)
        return static_cast<i32>(option->default_integer);
    return fallback;
}
