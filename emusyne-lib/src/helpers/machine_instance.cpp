#include <algorithm>
#include <cstring>
#include <utility>

#include "helpers/input_record.h"
#include "helpers/serialize/serialize.h"
#include "helpers/machine_instance.h"
#include "machines/construct_core.h"
machine_instance::~machine_instance() = default;

bool (*saved_binding_path_matches)(std::string_view saved, std::string_view live) = nullptr;

namespace
{

constexpr u32 machine_state_section_kind = 0x48575353;

template<typename T>
void write_value(serialized_state &state, const T &value) {
    Sadd(state, &value, sizeof(value));
}

void write_string(serialized_state &state, std::string_view value) {
    const u32 size = static_cast<u32>(value.size());
    write_value(state, size);
    Sadd(state, value.data(), size);
}

struct state_reader {
    const serialized_state &state;
    u64 offset{};
    u64 end{};

    template<typename T>
    bool read(T &value) {
        if (offset + sizeof(value) > end) return false;
        memcpy(&value, state.buf.data() + offset, sizeof(value));
        offset += sizeof(value);
        return true;
    }

    bool read_string(std::string &value) {
        u32 size = 0;
        if (!read(size) || offset + size > end) return false;
        value.assign(reinterpret_cast<const char *>(state.buf.data() + offset), size);
        offset += size;
        return true;
    }
};

bool same_binding_path(std::string_view saved, std::string_view live) {
    return saved == live || (saved_binding_path_matches && saved_binding_path_matches(saved, live));
}

void state_fail(deserialize_ret &result, std::string_view reason) {
    result.success = false;
    snprintf(result.reason, sizeof(result.reason), "%.*s", static_cast<i32>(reason.size()), reason.data());
}

}

void machine_instance::save_state(serialized_state &state) {
    state.kind = system->kind;
    system->save_state(state);

    state.new_section("hardware session", machine_state_section_kind, 1);
    write_value(state, construction.hash);
    write_string(state, construction.family->id.value);
    write_string(state, construction.mode->id.value);
    const u32 power_state = devices->power_state();
    write_value(state, power_state);

    const std::vector<device_instance *> live_devices = devices->devices();
    write_value(state, static_cast<u32>(live_devices.size()));
    for (const device_instance *device : live_devices) {
        write_value(state, device->id);
        write_string(state, device->type->id.value);
        write_value(state, static_cast<u32>(device->ownership));
        write_value(state, device->owner_id);
        write_value(state, static_cast<u8>(device->root));
        write_string(state, device->role_id);
    }

    write_value(state, static_cast<u32>(devices->relationships().size()));
    for (const device_relationship &relationship : devices->relationships()) {
        write_value(state, static_cast<u32>(relationship.relation));
        write_value(state, relationship.parent_id);
        write_value(state, relationship.child_id);
        write_string(state, relationship.port_id);
        write_string(state, relationship.endpoint_id);
    }

    write_value(state, static_cast<u32>(devices->resource_bindings().size()));
    for (const resource_binding_instance &binding : devices->resource_bindings()) {
        write_string(state, binding.slot_id);
        write_value(state, binding.owner_id);
        write_string(state, binding.resource_id);
        write_string(state, binding.backing_path);
        write_value(state, static_cast<u32>(binding.bound_at));
    }
    devices->save_device_states(state);
}

void machine_instance::load_state(serialized_state &state, deserialize_ret &result) {
    result = {};
    serialized_state_section *section = nullptr;
    for (serialized_state_section &candidate : state.sections) {
        if (candidate.kind != machine_state_section_kind) continue;
        if (section) {
            state_fail(result, "duplicate hardware session");
            return;
        }
        section = &candidate;
    }
    if (!section || section->version != 1 || section->offset + section->sz > state.buf.size()) {
        state_fail(result, "missing hardware session");
        return;
    }

    state_reader reader{
        .state = state,
        .offset = section->offset,
        .end = section->offset + section->sz,
    };
    u64 construction_hash = 0;
    std::string family_id;
    std::string mode_id;
    u32 saved_power_state = 0;
    if (!reader.read(construction_hash) || !reader.read_string(family_id) || !reader.read_string(mode_id) ||
        !reader.read(saved_power_state) || construction_hash != construction.hash ||
        family_id != construction.family->id.value || mode_id != construction.mode->id.value) {
        state_fail(result, "machine construction differs");
        return;
    }

    input_record_header topology;
    u32 device_count = 0;
    if (!reader.read(device_count)) {
        state_fail(result, "invalid hardware session");
        return;
    }
    topology.devices.reserve(device_count);
    for (u32 index = 0; index < device_count; ++index) {
        input_record_header::recorded_device device;
        u32 ownership = 0;
        u8 root = 0;
        if (!reader.read(device.id) || !reader.read_string(device.type_id) || !reader.read(ownership) ||
            !reader.read(device.owner_id) || !reader.read(root) || !reader.read_string(device.role_id) ||
            ownership > DO_independent) {
            state_fail(result, "invalid device topology");
            return;
        }
        device.ownership = static_cast<device_ownership>(ownership);
        device.root = root != 0;
        topology.devices.push_back(std::move(device));
    }

    u32 relationship_count = 0;
    if (!reader.read(relationship_count)) {
        state_fail(result, "invalid device topology");
        return;
    }
    topology.relationships.reserve(relationship_count);
    for (u32 index = 0; index < relationship_count; ++index) {
        input_record_header::recorded_relationship relationship;
        u32 relation = 0;
        if (!reader.read(relation) || !reader.read(relationship.parent_id) || !reader.read(relationship.child_id) ||
            !reader.read_string(relationship.port_id) || !reader.read_string(relationship.endpoint_id) ||
            relation > DR_inserted) {
            state_fail(result, "invalid device topology");
            return;
        }
        relationship.relation = static_cast<device_relation>(relation);
        topology.relationships.push_back(std::move(relationship));
    }

    std::vector<resource_binding_instance> saved_bindings;
    u32 resource_count = 0;
    if (!reader.read(resource_count)) {
        state_fail(result, "invalid resource bindings");
        return;
    }
    saved_bindings.reserve(resource_count);
    for (u32 index = 0; index < resource_count; ++index) {
        resource_binding_instance binding;
        u32 phase = 0;
        if (!reader.read_string(binding.slot_id) || !reader.read(binding.owner_id) ||
            !reader.read_string(binding.resource_id) || !reader.read_string(binding.backing_path) ||
            !reader.read(phase) || phase > CAP_runtime) {
            state_fail(result, "invalid resource bindings");
            return;
        }
        binding.bound_at = static_cast<config_apply_phase>(phase);
        saved_bindings.push_back(std::move(binding));
    }
    if (reader.offset != reader.end) {
        state_fail(result, "invalid hardware session");
        return;
    }

    session_error session_error;
    if (!input_record_apply_hardware_topology(*devices, topology, session_error)) {
        state_fail(result, session_error.message);
        return;
    }
    if (saved_power_state != devices->power_state()) {
        state_fail(result, "machine power state differs");
        return;
    }
    const std::span<const resource_binding_instance> live_bindings = devices->resource_bindings();
    if (saved_bindings.size() != live_bindings.size()) {
        state_fail(result, "resource bindings differ");
        return;
    }
    for (const resource_binding_instance &saved : saved_bindings) {
        auto live = std::find_if(live_bindings.begin(), live_bindings.end(), [&](const auto &candidate) {
            return candidate.slot_id == saved.slot_id;
        });
        if (live == live_bindings.end() || live->owner_id != saved.owner_id ||
            live->resource_id != saved.resource_id || !same_binding_path(saved.backing_path, live->backing_path) ||
            live->bound_at != saved.bound_at) {
            state_fail(result, "resource bindings differ");
            return;
        }
    }

    system->load_state(state, result);
    if (!result.success) return;
    if (!devices->load_device_states(state, session_error)) {
        state_fail(result, session_error.message);
        return;
    }
}

static bool apply_default_peripherals(machine_instance &machine, const core_mode_description &mode, device_instance_id root_id, session_error &error) {
    if (!mode.default_peripheral_profile) return true;

    peripheral_profile profile;
    profile.entries.reserve(mode.default_peripheral_profile->entries.size());
    for (const peripheral_profile_entry_description &entry : mode.default_peripheral_profile->entries) {
        profile.entries.push_back({
            .port_path = std::string(entry.port_path),
            .device_type_id = std::string(entry.device_type_id.value),
        });
    }
    return machine.devices->apply_peripheral_profile(root_id, profile, error);
}

std::unique_ptr<machine_instance> construct_machine(const machine_construction_request &request,
    configuration_error &error, const machine_runtime_config &runtime) {
    error.clear();
    if (!request.family || !request.mode) {
        machine_fail(error, CFE_unknown_mode, {}, "construction request has no core family or mode");
        return {};
    }

    hardware_catalog &catalog = get_hardware_catalog();
    if (catalog.find_core_family(request.family->id) != request.family ||
        catalog.find_core_mode(request.mode->id) != request.mode ||
        catalog.find_core_family_for_mode(request.mode->id) != request.family) {
        machine_fail(error, CFE_mode_mismatch, request.mode->id.value,
            "construction request does not reference the registered mode");
        return {};
    }

    auto machine = std::make_unique<machine_instance>();
    machine->construction = request;
    machine->system = construct_core(request, error, runtime);
    if (!machine->system) return {};

    const device_type_description *root_type = catalog.find_device_type(request.mode->root_device_type_id);
    if (!root_type) {
        machine_fail(error, CFE_device_graph, request.mode->root_device_type_id.value,
            "core mode root device type is not registered");
        return {};
    }

    machine->devices = std::make_unique<emulation_session>(catalog);
    session_error session_error;
    device_instance *root = machine->devices->add_root(*root_type, machine->system.get(), nullptr, session_error);
    if (!root || !machine->system->populate_hardware_session(*machine->devices, root ? root->id : 0, session_error) ||
        !apply_default_peripherals(*machine, *request.mode, root ? root->id : 0, session_error) ||
        !machine->devices->validate(session_error)) {
        machine_fail(error, CFE_device_graph, session_error.item_id,
            session_error.message.empty() ? "could not construct live device graph" : session_error.message);
        return {};
    }

    machine->root_device_id = root->id;
    return machine;
}
