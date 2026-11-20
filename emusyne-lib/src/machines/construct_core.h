#pragma once

#include <memory>
#include <string_view>

#include "helpers/machine_instance.h"

static bool machine_fail(configuration_error &error, configuration_error_kind kind, std::string_view field_id,
    std::string_view message) {
    error.kind = kind;
    error.field_id = field_id;
    error.message = message;
    return false;
}

std::unique_ptr<jsm_system> construct_core(const machine_construction_request &request,
    configuration_error &error, const machine_runtime_config &runtime);
