#include "helpers/build_info.h"
#include "helpers/hardware_catalog.h"
#include "emusyne_build_config.h"

namespace emusyne::build {
extern const char commit_stamp[];

const char *product_name() { return EMUSYNE_PRODUCT_NAME; }
const char *product_id() { return EMUSYNE_PRODUCT_ID; }
const char *product_version() { return EMUSYNE_PRODUCT_VERSION; }
const char *engine_version() { return EMUSYNE_ENGINE_VERSION; }
const char *engine_commit() { return commit_stamp; }
const char *cores() { return EMUSYNE_BUILT_CORES; }

std::string version_line() {
    return std::string(product_name()) + " " + product_version() + " (Emusyne engine " +
           engine_version() + ", " + engine_commit() + "; cores: " + cores() + ")";
}

std::string core_versions() {
    std::string out;
    for (const core_family_description *family : get_hardware_catalog().core_families())
        for (const core_mode_description &mode : family->modes)
            out += std::string(mode.id.value) + "  " + std::string(mode.label) + "  config schema " +
                   std::to_string(mode.config_schema_version) + "\n";
    return out;
}
}
