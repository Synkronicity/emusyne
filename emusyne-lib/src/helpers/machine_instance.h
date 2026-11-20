#pragma once

#include <memory>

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
