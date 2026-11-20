#include "machines/construct_core.h"
#include "emusyne_build_config.h"
#if EMUSYNE_HAS_CORE(apple2)
#include "system/apple2/apple2_catalog.h"
#endif
#if EMUSYNE_HAS_CORE(commodore64)
#include "system/commodore64/c64_catalog.h"
#endif
#if EMUSYNE_HAS_CORE(cosmac_vip)
#include "system/cosmac_vip/cosmac_vip_catalog.h"
#endif
#if EMUSYNE_HAS_CORE(mac)
#include "system/mac/mac_catalog.h"
#endif
#if EMUSYNE_HAS_CORE(pc)
#include "system/pc/pc_catalog.h"
#endif
#if EMUSYNE_HAS_CORE(xbox)
#include "system/xbox/xbox_catalog.h"
#endif

std::unique_ptr<jsm_system> construct_core(const machine_construction_request &request,
    configuration_error &error, const machine_runtime_config &runtime) {
#if EMUSYNE_HAS_CORE(xbox)
    if (request.mode->id == catalog_id{"xbox.lle"}) {
        system_config config;
        if (!xbox_system_config_from_request(request, config, error)) return {};
        config.xbox_dynamic_paced = config.xbox_dynamic_paced || runtime.xbox_dynamic_paced;
        config.xbox_dynamic = config.xbox_dynamic || config.xbox_dynamic_paced || runtime.xbox_dynamic;
        config.xbox_honest_fences = config.xbox_honest_fences || runtime.xbox_honest_fences;
        config.xbox_run_ahead_fences = config.xbox_run_ahead_fences || runtime.xbox_run_ahead_fences;
        return std::unique_ptr<jsm_system>(new_system(request.mode->system, config));
    }
#endif
#if EMUSYNE_HAS_CORE(pc)
    if (request.mode->id == catalog_id{"pc.lle"} || request.mode->id == catalog_id{"pc.early"}) {
        system_config config;
        if (!pc_system_config_from_request(request, config, error)) return {};
        if (runtime.pc_min_mhz || runtime.pc_target_mhz) {
            if (!runtime.pc_min_mhz || runtime.pc_min_mhz > runtime.pc_target_mhz ||
                runtime.pc_target_mhz > 1000) {
                machine_fail(error, CFE_invalid_value, "pc_realtime_clock",
                    "realtime clock requires 1 <= minimum <= target <= 1000 MHz");
                return {};
            }
            config.pc_realtime_clock = {runtime.pc_min_mhz, runtime.pc_target_mhz};
        }
        const bool dynamic = runtime.pc_dynamic || runtime.pc_dynamic_paced || config.pc_dynamic;
        if (dynamic && request.mode->id == catalog_id{"pc.early"}) {
            machine_fail(error, CFE_invalid_value, "pc_dynamic",
                "PC (Early) runs LLE timing only: HLE stops a CPU at its checkpoint page, which the "
                "8086-486 do not have");
            return {};
        }
        if (dynamic && config.pc_realtime_clock.min_mhz) {
            machine_fail(error, CFE_invalid_value, "pc_dynamic",
                "dynamic timing follows the host clock; it excludes the realtime clock governor");
            return {};
        }
        config.pc_dynamic = dynamic;
        config.pc_dynamic_paced = config.pc_dynamic_paced || runtime.pc_dynamic_paced;
        return std::unique_ptr<jsm_system>(new_system(request.mode->system, config));
    }
#endif
#if EMUSYNE_HAS_CORE(apple2)
    if (request.mode->id == catalog_id{"apple2.enhanced"}) {
        system_config config;
        if (!apple2_system_config_from_request(request, config, error)) return {};
        return std::unique_ptr<jsm_system>(new_system(request.mode->system, config));
    }
#endif
#if EMUSYNE_HAS_CORE(mac)
    if (request.mode->id == catalog_id{"mac.quadra_700"}) {
        system_config config;
        if (!mac_system_config_from_request(request, config, error)) return {};
        return std::unique_ptr<jsm_system>(new_system(request.mode->system, config));
    }
#endif
#if EMUSYNE_HAS_CORE(commodore64)
    if (request.mode->id == catalog_id{"c64.pal"} || request.mode->id == catalog_id{"c64.ntsc"}) {
        system_config config;
        if (!c64_system_config_from_request(request, config, error)) return {};
        return std::unique_ptr<jsm_system>(new_system(request.mode->system, config));
    }
#endif
#if EMUSYNE_HAS_CORE(cosmac_vip)
    if (request.mode->id == catalog_id{"cosmac_vip.original"}) {
        system_config config;
        if (!cosmac_vip_system_config_from_request(request, config, error)) return {};
        return std::unique_ptr<jsm_system>(new_system(request.mode->system, config));
    }
#endif
    if (request.mode->configuration.empty()) return std::unique_ptr<jsm_system>(new_system(request.mode->system));

    machine_fail(error, CFE_unsupported_mode, request.mode->id.value, "core mode has no constructor");
    return {};
}
