#pragma once

#include <string>
#include <string_view>
#include <vector>
#include <utility>
#include <cstdio>
#include "int.h"
#include "helpers/hardware_configuration.h"

struct emulation_session;
struct session_error;

extern const char *INPUT_RECORD_MAGIC;

struct input_record_header {
    std::string core_family;
    std::string core_mode;
    u32 config_schema_version = 0;
    u64 config_hash = 0;
    u64 construction_hash = 0;
    std::vector<configuration_assignment> machine_configuration;
    struct recorded_device {
        device_instance_id id{};
        std::string type_id;
        device_ownership ownership{DO_independent};
        device_instance_id owner_id{};
        bool root{};
        std::string role_id;
        u32 config_schema_version{};
        u64 config_hash{};
        std::vector<configuration_assignment> configuration;
    };
    struct recorded_relationship {
        device_relation relation{DR_attached};
        device_instance_id parent_id{};
        device_instance_id child_id{};
        std::string port_id;
        std::string endpoint_id;
    };
    std::vector<recorded_device> devices;
    std::vector<recorded_relationship> relationships;
    struct recorded_resource_binding {
        std::string slot_id;
        std::string backing_path;
        config_apply_phase bound_at{CAP_power_on};
    };
    std::vector<recorded_resource_binding> resource_bindings;
    std::string rom;
    std::string bios_dir;
    u32 rom_crc32 = 0;
    u32 bios_crc32 = 0;
    i64 rtc_epoch = -1;
    std::vector<std::pair<std::string, i32>> options;

    std::string vmu;
};

enum input_record_line_kind {
    IRLK_input,
    IRLK_device_create,
    IRLK_device_configure,
    IRLK_device_remove,
    IRLK_device_attach,
    IRLK_device_detach,
    IRLK_resource_bind,
    IRLK_resource_unbind,
    IRLK_chassis_control,
};

struct input_record_line {
    input_record_line_kind kind{IRLK_input};
    std::string spec;
    u64 nframes = 1;
    i64 rtc_epoch = -1;

    device_instance_id device_id{};
    device_instance_id parent_id{};
    device_instance_id owner_id{};
    std::string device_type_id;
    std::string port_id;
    std::string endpoint_id;
    device_ownership ownership{DO_independent};
    device_relation relation{DR_attached};
    bool root{};
    configuration_assignment device_configuration;

    std::string resource_slot_id;
    std::string resource_backing_path;
    config_apply_phase resource_phase{CAP_runtime};

    std::string interface_id;
    std::string control_id;
    u32 control_state{};
};

bool write_input_record_header(FILE *f, const input_record_header &hdr);
bool write_input_record_line(FILE *f, const input_record_line &ln);

bool read_input_record(const std::string &path, input_record_header &hdr, std::vector<input_record_line> &body);

void input_record_set_machine_construction(input_record_header &header, const machine_construction_request &request);
bool input_record_has_machine_construction(const input_record_header &header);
bool input_record_machine_construction_request(const input_record_header &header,
    machine_construction_request &request, configuration_error &error);

void input_record_set_hardware_topology(input_record_header &header, const emulation_session &session);
void input_record_set_resource_bindings(input_record_header &header, const emulation_session &session);
bool input_record_apply_hardware_topology(emulation_session &session, const input_record_header &header,
    session_error &error);
bool input_record_apply_hardware_event(emulation_session &session, const input_record_line &event,
    session_error &error);
bool input_record_chassis_event_has_semantic(const emulation_session &session, const input_record_line &event,
    catalog_id semantic_id);

std::vector<input_record_line> input_record_diff_hardware_topology(const input_record_header &before,
    const input_record_header &after);

std::vector<input_record_line> input_record_chassis_state_events(const emulation_session &session);

u32 input_record_token_player(std::string_view token, std::string_view &control);
