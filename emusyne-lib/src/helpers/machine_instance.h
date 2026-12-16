#pragma once

#include <memory>
#include <string_view>

#include "helpers/hardware_configuration.h"
#include "helpers/hardware_session.h"
#include "helpers/sys_interface.h"

struct machine_instance {
    machine_construction_request construction{};
    std::unique_ptr<jsm_system> system{};
    std::unique_ptr<emulation_session> devices{};
    device_instance_id root_device_id{};

    machine_instance() = default;
    ~machine_instance();

    machine_instance(const machine_instance &) = delete;
    machine_instance &operator=(const machine_instance &) = delete;
    machine_instance(machine_instance &&) = delete;
    machine_instance &operator=(machine_instance &&) = delete;

    void save_state(serialized_state &state);
    void load_state(serialized_state &state, deserialize_ret &result);
};

// A saved state's binding path whose bytes differ from the live one may still name the same file, written by an
// older host build in another encoding: the host may answer whether it does. Null: only equal bytes match.
extern bool (*saved_binding_path_matches)(std::string_view saved, std::string_view live);

struct machine_runtime_config {
    u32 pc_min_mhz{}, pc_target_mhz{};
    bool pc_dynamic{};
    bool pc_dynamic_paced{};
    bool xbox_dynamic{};
    bool xbox_dynamic_paced{};
    bool xbox_honest_fences{};
    bool xbox_run_ahead_fences{};
};
std::unique_ptr<machine_instance> construct_machine(const machine_construction_request &request,
    configuration_error &error, const machine_runtime_config &runtime = {});
