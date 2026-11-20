#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

#include "helpers/input_record.h"
#include "helpers/machine_instance.h"

static void require(bool condition, const char *message)
{
    if (condition) return;
    std::fprintf(stderr, "Input record smoke failed: %s\n", message);
    std::exit(1);
}

static bool validate_recording(const std::string &path) {
    input_record_header header;
    std::vector<input_record_line> body;
    if (!read_input_record(path, header, body)) {
        std::fprintf(stderr, "%s: invalid EINP2 syntax\n", path.c_str());
        return false;
    }
    configuration_error configuration_error;
    machine_construction_request request;
    if (!input_record_machine_construction_request(header, request, configuration_error)) {
        std::fprintf(stderr, "%s: %s\n", path.c_str(), configuration_error.message.c_str());
        return false;
    }
    std::unique_ptr<machine_instance> machine = construct_machine(request, configuration_error);
    if (!machine || !machine->devices) {
        std::fprintf(stderr, "%s: cannot construct machine: %s\n", path.c_str(), configuration_error.message.c_str());
        return false;
    }
    session_error session_error;
    if (!input_record_apply_hardware_topology(*machine->devices, header, session_error)) {
        std::fprintf(stderr, "%s: invalid topology: %s\n", path.c_str(), session_error.message.c_str());
        return false;
    }
    for (const input_record_line &line : body) {
        if (line.kind == IRLK_input || line.kind == IRLK_resource_bind || line.kind == IRLK_resource_unbind) continue;
        if (!input_record_apply_hardware_event(*machine->devices, line, session_error)) {
            std::fprintf(stderr, "%s: invalid hardware event: %s\n", path.c_str(), session_error.message.c_str());
            return false;
        }
    }
    std::printf("%s: valid EINP2\n", path.c_str());
    return true;
}

int main(int argc, char **argv) {
    // The --legacy guard consumes its argument after main's argc was fixed; argv ends at null.
    if (argc > 1 && argv[1]) {
        bool valid = true;
        for (int index = 1; index < argc && argv[index]; ++index)
            if (!validate_recording(argv[index])) valid = false;
        return valid ? 0 : 1;
    }

    const hardware_catalog &catalog = get_hardware_catalog();
    for (JKEYS key : {JK_A, JK_0, JK_ENTER, JK_ESC, JK_CTRL, JK_RSHIFT, JK_UP, JK_NUM9, JK_F7}) {
        const std::string_view token = hid_key_token_for_jkey(key);
        require(!token.empty() && jkey_for_hid_key_token(token) == key, "keyboard token round-trip");
    }
    require(jkey_for_hid_key_token("escape") == JK_ESC && jkey_for_hid_key_token("arrow_left") == JK_LEFT &&
            jkey_for_hid_key_token("esc") == JK_NONE,
        "keyboard input uses canonical HID tokens only");
    configuration_error error;
    machine_construction_request request;

    // A PC recording made after `board` and `disk_model` were added, but before `video`, keeps
    // its hash: it assigns the first two (hashed as recorded) and not the third (its
    // historical choice, left out). The values and hash are the Deus Ex intro benchmark's.
    {
        std::vector<configuration_assignment> recorded;
        for (const auto &[field, choice] : std::initializer_list<std::pair<const char *, const char *>>{
                 {"cpu", "pentium_2"}, {"cpu_mhz", "300_mhz"}, {"board", "compatible"},
                 {"bios", "bochs"}, {"bios_rev", "seabios"}, {"sound_card", "sound_blaster_16"},
                 {"ram", "64_mb"}, {"boot", "hard_disk"}, {"disk_model", "instant"}})
            recorded.push_back({field, make_choice_value(choice)});
        machine_construction_request pc;
        require(make_machine_construction_request(catalog, {"pc"}, {"pc.lle"}, recorded, pc, error),
                error.message.c_str());
        require(pc.configuration.hash == 0xf5754445f41cdcdbull,
                "a recording keeps its hash across fields added after it");
        require(pc.hash == 0xad33c1bde0e02e68ull,
                "a recording keeps its construction hash across fields added after it");
        const auto *video = pc.configuration.find("video");
        require(video && video->value.text == "et4000", "an unassigned later field is its historical choice");
    }

    require(make_machine_construction_request(
                    catalog, {"dreamcast"}, {"dreamcast.retail"},
                    {}, request, error),
            error.message.c_str());

    input_record_header header;
    input_record_set_machine_construction(header, request);
    header.rom = "smoke.gdi";
    header.rtc_epoch = 1'700'000'000;
    header.options.emplace_back("sh4_interp_mode", 2);
    std::unique_ptr<machine_instance> machine = construct_machine(request, error);
    require(machine && machine->devices, "construct catalog-owned Dreamcast session");
    input_record_set_hardware_topology(header, *machine->devices);
    header.resource_bindings.push_back({
        .slot_id = "disc",
        .backing_path = "/tmp/smoke disc.gdi",
        .bound_at = CAP_power_on,
    });

    session_error session_error;
    require(machine->devices->set_port_device_type(machine->root_device_id, {"maple.b"}, {"dreamcast.keyboard"},
                session_error),
        session_error.message.c_str());
    device_instance_id controller_a = 0;
    for (const device_relationship &relationship : machine->devices->relationships())
        if (relationship.parent_id == machine->root_device_id && relationship.port_id == "maple.a")
            controller_a = relationship.child_id;
    require(controller_a != 0, "find Dreamcast controller A");
    require(machine->devices->set_port_device_type(controller_a, {"expansion.1"}, {"dreamcast.rumble_pack"},
                session_error),
        session_error.message.c_str());

    input_record_header changed;
    input_record_set_hardware_topology(changed, *machine->devices);
    std::vector<input_record_line> events = input_record_diff_hardware_topology(header, changed);
    require(!events.empty(), "Dreamcast topology changes produce events");

    device_instance_id keyboard_id = 0;
    device_instance_id rumble_id = 0;
    for (const input_record_header::recorded_device &device : changed.devices) {
        if (device.type_id == "dreamcast.keyboard") keyboard_id = device.id;
        else if (device.type_id == "dreamcast.rumble_pack")
            rumble_id = device.id;
    }
    require(keyboard_id == 8 && rumble_id == 9, "replacements get monotonic instance IDs");
    require(machine->devices->set_port_device_type(machine->root_device_id, {"maple.b"}, {"dreamcast.controller"},
                session_error) &&
            machine->devices->set_port_device_type(controller_a, {"expansion.1"}, {"dreamcast.vmu"}, session_error),
        session_error.message.c_str());
    device_instance_id largest_id = 0;
    for (const device_instance *device : machine->devices->devices()) largest_id = std::max(largest_id, device->id);
    require(largest_id == 11, "removed instance IDs are never reused");

    std::vector<input_record_line> chassis_states = input_record_chassis_state_events(*machine->devices);
    auto reset_state = std::find_if(chassis_states.begin(), chassis_states.end(),
        [](const input_record_line &event) { return event.control_id == "reset"; });
    require(reset_state != chassis_states.end() && reset_state->control_state == 0,
        "snapshot Dreamcast chassis controls");
    input_record_line reset_event = *reset_state;
    reset_event.control_state = 1;
    require(input_record_apply_hardware_event(*machine->devices, reset_event, session_error),
        session_error.message.c_str());
    chassis_states = input_record_chassis_state_events(*machine->devices);
    reset_state = std::find_if(chassis_states.begin(), chassis_states.end(),
        [](const input_record_line &event) { return event.control_id == "reset"; });
    require(reset_state != chassis_states.end() && reset_state->control_state == 1,
        "apply recorded chassis control state");

    input_record_line input;
    input.kind = IRLK_input;
    input.spec = "a,lx=32768";
    input.nframes = 7;
    input.rtc_epoch = header.rtc_epoch;

    std::filesystem::path path =
            std::filesystem::temp_directory_path()
            / "emusyne-input-record-smoke.einp";
    FILE *file = std::fopen(path.string().c_str(), "wb");
    require(file != nullptr, "open temporary EINP2");
    require(write_input_record_header(file, header),
            "write canonical EINP2 header");
    require(write_input_record_line(file, input),
            "write input run");
    for (const input_record_line &event : events)
        require(write_input_record_line(file, event),
                "write topology event");
    require(write_input_record_line(file, reset_event), "write chassis control event");
    input_record_line bind_resource;
    bind_resource.kind = IRLK_resource_bind;
    bind_resource.resource_slot_id = "disc";
    bind_resource.resource_backing_path = "/tmp/disc two.gdi";
    bind_resource.resource_phase = CAP_runtime;
    require(write_input_record_line(file, bind_resource), "write resource bind event");
    input_record_line unbind_resource;
    unbind_resource.kind = IRLK_resource_unbind;
    unbind_resource.resource_slot_id = "disc";
    require(write_input_record_line(file, unbind_resource), "write resource unbind event");
    std::fclose(file);

    input_record_header parsed;
    std::vector<input_record_line> parsed_body;
    require(read_input_record(path.string(), parsed, parsed_body),
            "read EINP2");
    require(parsed.core_family == "dreamcast"
            && parsed.core_mode == "dreamcast.retail",
            "round-trip stable core identity");
    require(parsed.config_schema_version
                    == request.configuration.schema_version
            && parsed.config_hash == request.configuration.hash
            && parsed.construction_hash == request.hash,
            "round-trip construction hashes");
    require(parsed.devices.size() == header.devices.size()
            && parsed.relationships.size()
                    == header.relationships.size(),
            "round-trip initial topology");
    require(parsed.resource_bindings.size() == 1 && parsed.resource_bindings[0].slot_id == "disc" &&
            parsed.resource_bindings[0].backing_path == "/tmp/smoke disc.gdi" &&
            parsed.resource_bindings[0].bound_at == CAP_power_on,
        "round-trip initial resource bindings");
    require(parsed_body.size() == events.size() + 4 && parsed_body.front().kind == IRLK_input &&
            parsed_body.front().nframes == 7,
        "round-trip input and ordered events");
    require(parsed_body[events.size() + 1].kind == IRLK_chassis_control &&
            parsed_body[events.size() + 1].device_id == reset_event.device_id &&
            parsed_body[events.size() + 1].interface_id == "chassis" &&
            parsed_body[events.size() + 1].control_id == "reset" && parsed_body[events.size() + 1].control_state == 1,
        "round-trip chassis control event");
    require(parsed_body[parsed_body.size() - 2].kind == IRLK_resource_bind &&
            parsed_body[parsed_body.size() - 2].resource_slot_id == "disc" &&
            parsed_body[parsed_body.size() - 2].resource_backing_path == "/tmp/disc two.gdi" &&
            parsed_body.back().kind == IRLK_resource_unbind && parsed_body.back().resource_slot_id == "disc",
        "round-trip resource journal");

    machine_construction_request parsed_request;
    require(input_record_machine_construction_request(
                    parsed, parsed_request, error)
            && parsed_request.hash == request.hash,
            "rebuild exact construction request");
    parsed.construction_hash ^= 1;
    require(!input_record_machine_construction_request(
                    parsed, parsed_request, error)
            && error.kind == CFE_hash_mismatch,
            "reject construction hash drift");

    // Recordings made before devices had roles: device lines carry seven values.
    {
        const std::filesystem::path old_path =
                std::filesystem::temp_directory_path() / "emusyne-input-record-roleless.einp";
        FILE *old_file = std::fopen(old_path.string().c_str(), "wb");
        require(old_file != nullptr, "open temporary role-less EINP2");
        std::fputs("EINP2\n"
                   "core_family dreamcast\n"
                   "core_mode dreamcast.retail\n"
                   "config_schema 1\n"
                   "config_hash 392209f14dea4c24\n"
                   "construction_hash 19261f347dd519f3\n"
                   "device 1 dreamcast.console root 0 1 0 0000000000000000\n"
                   "device 2 dreamcast.controller independent 0 0 0 0000000000000000\n"
                   "device 6 dreamcast.vmu independent 0 0 0 0000000000000000\n"
                   "device 7 dreamcast.vmu independent 0 0 0 0000000000000000\n"
                   "relationship attached 1 2 maple.a maple\n"
                   "relationship attached 2 6 expansion.1 maple.expansion\n"
                   "relationship attached 2 7 expansion.2 maple.expansion\n"
                   "rom smoke.chd\n"
                   "\n"
                   "- 60\n", old_file);
        std::fclose(old_file);
        input_record_header old_header;
        std::vector<input_record_line> old_body;
        require(read_input_record(old_path.string(), old_header, old_body), "read role-less EINP2");
        require(old_header.devices.size() == 4 && old_header.devices[0].root &&
                    old_header.devices[0].ownership == DO_root && old_header.devices[1].type_id == "dreamcast.controller" &&
                    std::all_of(old_header.devices.begin(), old_header.devices.end(),
                        [](const auto &device) { return device.role_id.empty(); }),
            "role-less devices");
        machine_construction_request old_request;
        require(input_record_machine_construction_request(old_header, old_request, error),
            "construct a role-less recording");
        std::filesystem::remove(old_path);
    }

    input_record_header incomplete;
    incomplete.core_family = "dreamcast";
    require(!input_record_has_machine_construction(incomplete),
            "reject partial construction identity");

    // Controller tokens name their player: bare is the first, pN: the Nth.
    std::string_view control;
    require(input_record_token_player("start", control) == 0 && control == "start", "bare token is player 1");
    require(input_record_token_player("p2:start", control) == 1 && control == "start", "p2 prefix");
    require(input_record_token_player("p4:left_stick_x=0", control) == 3 && control == "left_stick_x=0",
            "p4 analog prefix");
    require(input_record_token_player("pause", control) == 0 && control == "pause", "p-word is a control");

    std::error_code remove_error;
    std::filesystem::remove(path, remove_error);
    std::printf(
            "Input record smoke: mode=%s request_hash=%llu events=%zu\n",
            header.core_mode.c_str(),
            static_cast<unsigned long long>(request.hash),
            events.size());
    return 0;
}
