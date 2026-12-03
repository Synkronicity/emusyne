#include "machines/hardware_catalog_builtin.h"
#include "emusyne_build_config.h"

#include "component/controller/sega_de9.h"
#if EMUSYNE_HAS_CORE(pc)
#include "system/pc/pc_catalog.h"
#endif
#if EMUSYNE_HAS_CORE(xbox)
#include "system/xbox/xbox_catalog.h"
#endif
#if EMUSYNE_HAS_CORE(xbox360)
#include "system/xbox360/xbox360_catalog.h"
#endif
#if EMUSYNE_HAS_CORE(apple2)
#include "system/apple2/apple2_catalog.h"
#endif
#if EMUSYNE_HAS_CORE(atari2600)
#include "system/atari2600/atari2600_catalog.h"
#endif
#if EMUSYNE_HAS_CORE(dreamcast)
#include "system/dreamcast/dc_catalog.h"
#endif
#if EMUSYNE_HAS_CORE(nes)
#include "system/nes/nes_catalog.h"
#endif
#if EMUSYNE_HAS_CORE(ps1)
#include "system/ps1/ps1_catalog.h"
#endif
#if EMUSYNE_HAS_CORE(gb)
#include "system/gb/gb_catalog.h"
#endif
#if EMUSYNE_HAS_CORE(gba)
#include "system/gba/gba_catalog.h"
#endif
#if EMUSYNE_HAS_CORE(nds)
#include "system/nds/nds_catalog.h"
#endif
#if EMUSYNE_HAS_CORE(snes)
#include "system/snes/snes_catalog.h"
#endif
#if EMUSYNE_HAS_CORE(sms_gg)
#include "system/sms_gg/sms_gg_catalog.h"
#endif
#if EMUSYNE_HAS_CORE(pv1000)
#include "system/pv1000/pv1000_catalog.h"
#endif
#if EMUSYNE_HAS_CORE(cosmac_vip)
#include "system/cosmac_vip/cosmac_vip_catalog.h"
#endif
#if EMUSYNE_HAS_CORE(neogeo)
#include "system/neogeo/neogeo_catalog.h"
#endif
#if EMUSYNE_HAS_CORE(ngp)
#include "system/ngp/ngp_catalog.h"
#endif
#if EMUSYNE_HAS_CORE(tg16)
#include "system/tg16/tg16_catalog.h"
#endif
#if EMUSYNE_HAS_CORE(genesis)
#include "system/genesis/genesis_catalog.h"
#endif
#if EMUSYNE_HAS_CORE(mac)
#include "system/mac/mac_catalog.h"
#endif
#if EMUSYNE_HAS_CORE(commodore64)
#include "system/commodore64/c64_catalog.h"
#endif
#if EMUSYNE_HAS_CORE(galaksija)
#include "system/galaksija/galaksija_catalog.h"
#endif
#if EMUSYNE_HAS_CORE(zxspectrum)
#include "system/zxspectrum/zxspectrum_catalog.h"
#endif

bool register_builtin_hardware(hardware_catalog &catalog, catalog_error &error)
{
    bool ok = true;
#if EMUSYNE_HAS_CORE(genesis) || EMUSYNE_HAS_CORE(sms_gg) || EMUSYNE_HAS_CORE(pv1000)
    ok = ok && catalog.register_attachment_contract(sega_de9_attachment_contract, error);
#endif
#if EMUSYNE_HAS_CORE(apple2)
    ok = ok && register_apple2_hardware(catalog, error);
#endif
#if EMUSYNE_HAS_CORE(atari2600)
    ok = ok && register_atari2600_hardware(catalog, error);
#endif
#if EMUSYNE_HAS_CORE(cosmac_vip)
    ok = ok && register_cosmac_vip_hardware(catalog, error);
#endif
#if EMUSYNE_HAS_CORE(commodore64)
    ok = ok && register_c64_hardware(catalog, error);
#endif
#if EMUSYNE_HAS_CORE(pc)
    ok = ok && register_pc_hardware(catalog, error);
#endif
#if EMUSYNE_HAS_CORE(xbox)
    ok = ok && register_xbox_hardware(catalog, error);
#endif
#if EMUSYNE_HAS_CORE(xbox360)
    ok = ok && register_xbox360_hardware(catalog, error);
#endif
#if EMUSYNE_HAS_CORE(dreamcast)
    ok = ok && register_dreamcast_hardware(catalog, error);
#endif
#if EMUSYNE_HAS_CORE(gb)
    ok = ok && register_gb_hardware(catalog, error);
#endif
#if EMUSYNE_HAS_CORE(gba)
    ok = ok && register_gba_hardware(catalog, error);
#endif
#if EMUSYNE_HAS_CORE(genesis)
    ok = ok && register_genesis_hardware(catalog, error);
#endif
#if EMUSYNE_HAS_CORE(galaksija)
    ok = ok && register_galaksija_hardware(catalog, error);
#endif
#if EMUSYNE_HAS_CORE(mac)
    ok = ok && register_mac_hardware(catalog, error);
#endif
#if EMUSYNE_HAS_CORE(nds)
    ok = ok && register_nds_hardware(catalog, error);
#endif
#if EMUSYNE_HAS_CORE(nes)
    ok = ok && register_nes_hardware(catalog, error);
#endif
#if EMUSYNE_HAS_CORE(neogeo)
    ok = ok && register_neogeo_hardware(catalog, error);
#endif
#if EMUSYNE_HAS_CORE(ngp)
    ok = ok && register_ngp_hardware(catalog, error);
#endif
#if EMUSYNE_HAS_CORE(ps1)
    ok = ok && register_ps1_hardware(catalog, error);
#endif
#if EMUSYNE_HAS_CORE(pv1000)
    ok = ok && register_pv1000_hardware(catalog, error);
#endif
#if EMUSYNE_HAS_CORE(sms_gg)
    ok = ok && register_sms_gg_hardware(catalog, error);
#endif
#if EMUSYNE_HAS_CORE(snes)
    ok = ok && register_snes_hardware(catalog, error);
#endif
#if EMUSYNE_HAS_CORE(tg16)
    ok = ok && register_tg16_hardware(catalog, error);
#endif
#if EMUSYNE_HAS_CORE(zxspectrum)
    ok = ok && register_zxspectrum_hardware(catalog, error);
#endif
    return ok;
}
