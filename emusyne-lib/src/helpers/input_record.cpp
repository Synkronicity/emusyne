#include "input_record.h"

#include <algorithm>
#include <charconv>
#include <cstring>
#include <cstdlib>
#include <fstream>
#include <iomanip>
#include <limits>
#include <sstream>

#include "helpers/hardware_session.h"
#include "helpers/physical_io.h"

const char *INPUT_RECORD_MAGIC = "EINP3";
static const char *INPUT_RECORD_MAGIC_LEGACY = "EINP2";

static std::string ir_trim(const std::string &s) {
    size_t a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return "";
    size_t b = s.find_last_not_of(" \t\r\n");
    return s.substr(a, b - a + 1);
}

static bool stream_at_end(std::istringstream &stream) {
    stream >> std::ws;
    return stream.eof();
}

template<typename value_type> static bool parse_integer(const std::string &text, i32 base, value_type &value) {
    if (text.empty()) return false;
    const char *begin = text.data();
    const char *end = begin + text.size();
    const std::from_chars_result result = std::from_chars(begin, end, value, base);
    return result.ec == std::errc{} && result.ptr == end;
}

static const char *ownership_name(device_ownership ownership)
{
    switch (ownership) {
        case DO_root: return "root";
        case DO_integrated: return "integrated";
        case DO_installed: return "installed";
        case DO_independent: return "independent";
    }
    return "independent";
}

static bool parse_ownership(const std::string &text, device_ownership &ownership)
{
    if (text == "root") ownership = DO_root;
    else if (text == "integrated") ownership = DO_integrated;
    else if (text == "installed") ownership = DO_installed;
    else if (text == "independent") ownership = DO_independent;
    else return false;
    return true;
}

static const char *relation_name(device_relation relation)
{
    switch (relation) {
        case DR_contained: return "contained";
        case DR_attached: return "attached";
        case DR_inserted: return "inserted";
    }
    return "attached";
}

static bool parse_relation(const std::string &text, device_relation &relation)
{
    if (text == "contained") relation = DR_contained;
    else if (text == "attached") relation = DR_attached;
    else if (text == "inserted") relation = DR_inserted;
    else return false;
    return true;
}

static const char *apply_phase_name(config_apply_phase phase) {
    switch (phase) {
        case CAP_construct: return "construct";
        case CAP_power_on: return "power_on";
        case CAP_reset: return "reset";
        case CAP_runtime: return "runtime";
    }
    return "power_on";
}

static bool parse_apply_phase(const std::string &text, config_apply_phase &phase) {
    if (text == "construct") phase = CAP_construct;
    else if (text == "power_on")
        phase = CAP_power_on;
    else if (text == "reset")
        phase = CAP_reset;
    else if (text == "runtime")
        phase = CAP_runtime;
    else
        return false;
    return true;
}

static const char *configuration_kind_name(config_value_kind kind)
{
    switch (kind) {
        case CVK_boolean: return "boolean";
        case CVK_integer: return "integer";
        case CVK_choice: return "choice";
        case CVK_string: return "string";
    }
    return nullptr;
}

static void write_configuration_value(FILE *f, const configuration_value &value)
{
    if (value.kind == CVK_boolean || value.kind == CVK_integer) {
        fprintf(f, "%lld", static_cast<long long>(value.integer));
        return;
    }
    std::ostringstream escaped;
    escaped << std::quoted(value.text);
    fprintf(f, "%s", escaped.str().c_str());
}

static bool read_configuration_value(std::istringstream &stream, const std::string &kind,
                                     configuration_value &value)
{
    if (kind == "boolean" || kind == "integer") {
        i64 number;
        if (!(stream >> number)) return false;
        if (kind == "boolean" && number != 0 && number != 1) return false;
        value = kind == "boolean" ? make_boolean_value(number != 0)
                                   : make_integer_value(number);
        return true;
    }
    if (kind == "choice" || kind == "string") {
        std::string text;
        if (!(stream >> std::quoted(text))) return false;
        value = kind == "choice" ? make_choice_value(text) : make_string_value(text);
        return true;
    }
    return false;
}

bool write_input_record_header(FILE *f, const input_record_header &hdr) {
    if (!f) return false;
    if (!input_record_has_machine_construction(hdr)) return false;
    fprintf(f, "%s\n", INPUT_RECORD_MAGIC);
    if (!hdr.core_family.empty()) fprintf(f, "core_family %s\n", hdr.core_family.c_str());
    if (!hdr.core_mode.empty()) fprintf(f, "core_mode %s\n", hdr.core_mode.c_str());
    if (hdr.config_schema_version)
        fprintf(f, "config_schema %u\n", hdr.config_schema_version);
    if (hdr.config_hash)
        fprintf(f, "config_hash %016llx\n",
                static_cast<unsigned long long>(hdr.config_hash));
    if (hdr.construction_hash)
        fprintf(f, "construction_hash %016llx\n",
                static_cast<unsigned long long>(hdr.construction_hash));
    for (const configuration_assignment &assignment : hdr.machine_configuration) {
        const configuration_value &value = assignment.value;
        const char *kind = configuration_kind_name(value.kind);
        if (!kind) continue;
        fprintf(f, "config %s %s ", assignment.field_id.c_str(), kind);
        write_configuration_value(f, value);
        fprintf(f, "\n");
    }
    for (const input_record_header::recorded_device &device : hdr.devices) {
        fprintf(f, "device %llu %s %s %llu %d %s %u %016llx\n",
                static_cast<unsigned long long>(device.id), device.type_id.c_str(),
                ownership_name(device.ownership),
                static_cast<unsigned long long>(device.owner_id), device.root ? 1 : 0,
                device.role_id.empty() ? "-" : device.role_id.c_str(),
                device.config_schema_version,
                static_cast<unsigned long long>(device.config_hash));
        for (const configuration_assignment &assignment : device.configuration) {
            const char *kind = configuration_kind_name(assignment.value.kind);
            if (!kind) continue;
            fprintf(f, "device_config %llu %s %s ",
                    static_cast<unsigned long long>(device.id),
                    assignment.field_id.c_str(), kind);
            write_configuration_value(f, assignment.value);
            fprintf(f, "\n");
        }
    }
    for (const input_record_header::recorded_relationship &relationship
            : hdr.relationships) {
        fprintf(f, "relationship %s %llu %llu %s %s\n",
                relation_name(relationship.relation),
                static_cast<unsigned long long>(relationship.parent_id),
                static_cast<unsigned long long>(relationship.child_id),
                relationship.port_id.empty() ? "-" : relationship.port_id.c_str(),
                relationship.endpoint_id.empty() ? "-" : relationship.endpoint_id.c_str());
    }
    for (const input_record_header::recorded_resource_binding &binding : hdr.resource_bindings) {
        std::ostringstream escaped;
        escaped << std::quoted(binding.backing_path);
        fprintf(f, "resource_binding %s %s %s\n", binding.slot_id.c_str(), apply_phase_name(binding.bound_at),
            escaped.str().c_str());
    }
    if (!hdr.rom.empty()) fprintf(f, "rom %s\n", hdr.rom.c_str());
    if (hdr.rom_crc32) fprintf(f, "rom_crc32 %08x\n", hdr.rom_crc32);
    if (!hdr.bios_dir.empty()) fprintf(f, "bios_dir %s\n", hdr.bios_dir.c_str());
    if (hdr.bios_crc32) fprintf(f, "bios_crc32 %08x\n", hdr.bios_crc32);
    if (hdr.rtc_epoch >= 0) fprintf(f, "rtc_epoch %lld\n", static_cast<long long>(hdr.rtc_epoch));
    for (auto &o : hdr.options) fprintf(f, "option %s %d\n", o.first.c_str(), o.second);
    if (!hdr.vmu.empty()) fprintf(f, "vmu %s\n", hdr.vmu.c_str());
    fprintf(f, "\n");
    return true;
}

bool write_input_record_line(FILE *f, const input_record_line &ln) {
    if (!f) return false;
    switch (ln.kind) {
        case IRLK_device_create:
            fprintf(f, "@device-create %llu %s %s %llu %d\n",
                    static_cast<unsigned long long>(ln.device_id),
                    ln.device_type_id.c_str(), ownership_name(ln.ownership),
                    static_cast<unsigned long long>(ln.owner_id), ln.root ? 1 : 0);
            return true;
        case IRLK_device_configure: {
            const char *kind = configuration_kind_name(ln.device_configuration.value.kind);
            if (!kind) return false;
            fprintf(f, "@device-configure %llu %s %s ",
                    static_cast<unsigned long long>(ln.device_id),
                    ln.device_configuration.field_id.c_str(), kind);
            write_configuration_value(f, ln.device_configuration.value);
            fprintf(f, "\n");
            return true;
        }
        case IRLK_device_remove:
            fprintf(f, "@device-remove %llu\n",
                    static_cast<unsigned long long>(ln.device_id));
            return true;
        case IRLK_device_attach:
            fprintf(f, "@device-attach %s %llu %llu %s %s\n",
                    relation_name(ln.relation),
                    static_cast<unsigned long long>(ln.parent_id),
                    static_cast<unsigned long long>(ln.device_id),
                    ln.port_id.empty() ? "-" : ln.port_id.c_str(),
                    ln.endpoint_id.empty() ? "-" : ln.endpoint_id.c_str());
            return true;
        case IRLK_device_detach:
            fprintf(f, "@device-detach %llu %llu %s\n",
                    static_cast<unsigned long long>(ln.parent_id),
                    static_cast<unsigned long long>(ln.device_id),
                    ln.port_id.empty() ? "-" : ln.port_id.c_str());
            return true;
        case IRLK_resource_bind: {
            if (ln.resource_slot_id.empty() || ln.resource_backing_path.empty()) return false;
            std::ostringstream escaped;
            escaped << std::quoted(ln.resource_backing_path);
            fprintf(f, "@resource-bind %s %s %s\n", ln.resource_slot_id.c_str(), apply_phase_name(ln.resource_phase),
                escaped.str().c_str());
            return true;
        }
        case IRLK_resource_unbind:
            if (ln.resource_slot_id.empty()) return false;
            fprintf(f, "@resource-unbind %s\n", ln.resource_slot_id.c_str());
            return true;
        case IRLK_chassis_control:
            if (!ln.device_id || ln.interface_id.empty() || ln.control_id.empty() || ln.control_state > 1) return false;
            fprintf(f, "@chassis-control %llu %s %s %u\n", static_cast<unsigned long long>(ln.device_id),
                ln.interface_id.c_str(), ln.control_id.c_str(), ln.control_state);
            return true;
        case IRLK_input:
            break;
    }
    fprintf(f, "%s %llu", ln.spec.empty() ? "-" : ln.spec.c_str(), static_cast<unsigned long long>(ln.nframes));
    if (ln.rtc_epoch >= 0) fprintf(f, " rtc=%lld", static_cast<long long>(ln.rtc_epoch));
    fprintf(f, "\n");
    return true;
}

static bool same_recorded_relationship(const input_record_header::recorded_relationship &left,
    const input_record_header::recorded_relationship &right) {
    return left.relation == right.relation && left.parent_id == right.parent_id && left.child_id == right.child_id &&
        left.port_id == right.port_id && left.endpoint_id == right.endpoint_id;
}

void input_record_set_hardware_topology(input_record_header &header, const emulation_session &session) {
    header.devices.clear();
    header.relationships.clear();
    for (const device_instance *device : session.devices()) {
        header.devices.push_back({
            .id = device->id,
            .type_id = std::string(device->type->id.value),
            .ownership = device->ownership,
            .owner_id = device->owner_id,
            .root = device->root,
            .role_id = device->role_id,
        });
    }
    for (const device_relationship &relationship : session.relationships()) {
        header.relationships.push_back({
            .relation = relationship.relation,
            .parent_id = relationship.parent_id,
            .child_id = relationship.child_id,
            .port_id = relationship.port_id,
            .endpoint_id = relationship.endpoint_id,
        });
    }
}

void input_record_set_resource_bindings(input_record_header &header, const emulation_session &session) {
    header.resource_bindings.clear();
    for (const resource_binding_instance &binding : session.resource_bindings()) {
        header.resource_bindings.push_back({
            .slot_id = binding.slot_id,
            .backing_path = binding.backing_path,
            .bound_at = binding.bound_at,
        });
    }
}

static bool topology_fail(session_error &error, session_error_kind kind, device_instance_id device_id,
    device_instance_id related_device_id, std::string_view item_id, std::string_view message) {
    error.kind = kind;
    error.device_id = device_id;
    error.related_device_id = related_device_id;
    error.item_id = item_id;
    error.message = message;
    return false;
}

static bool recorded_devices_match_session(const input_record_header &header, const emulation_session &session,
    session_error &error) {
    const std::vector<const device_instance *> devices = session.devices();
    if (header.devices.size() != devices.size())
        return topology_fail(error, SEK_invalid_topology, 0, 0, {}, "recorded and constructed device counts differ");

    for (const device_instance *device : devices) {
        auto recorded = std::find_if(header.devices.begin(), header.devices.end(),
            [&](const input_record_header::recorded_device &candidate) { return candidate.id == device->id; });
        if (recorded == header.devices.end())
            return topology_fail(error, SEK_missing_device, device->id, 0, {},
                "constructed device is absent from recorded topology");
        if (recorded->type_id != device->type->id.value || recorded->ownership != device->ownership ||
            recorded->owner_id != device->owner_id || recorded->root != device->root ||
            recorded->role_id != device->role_id)
            return topology_fail(error, SEK_invalid_topology, device->id, recorded->owner_id, recorded->type_id,
                "recorded device identity does not match construction");
        if (!recorded->configuration.empty() || recorded->config_schema_version || recorded->config_hash)
            return topology_fail(error, SEK_invalid_topology, device->id, 0, recorded->type_id,
                "constructed device has no resolved peripheral configuration");
    }

    for (size_t index = 0; index < header.devices.size(); index++) {
        if (!session.find_device(header.devices[index].id))
            return topology_fail(error, SEK_missing_device, header.devices[index].id, 0, header.devices[index].type_id,
                "recorded device is absent from construction");
        for (size_t earlier = 0; earlier < index; earlier++) {
            if (header.devices[earlier].id == header.devices[index].id)
                return topology_fail(error, SEK_invalid_topology, header.devices[index].id, 0, {},
                    "recorded device ID is duplicated");
        }
    }
    return true;
}

bool input_record_apply_hardware_topology(emulation_session &session, const input_record_header &header,
    session_error &error) {
    error.clear();
    session_error identity_error;
    if (!recorded_devices_match_session(header, session, identity_error)) {
        for (size_t index = 0; index < header.devices.size(); index++) {
            const auto &recorded = header.devices[index];
            for (size_t earlier = 0; earlier < index; earlier++)
                if (header.devices[earlier].id == recorded.id)
                    return topology_fail(error, SEK_invalid_topology, recorded.id, 0, {},
                        "recorded device ID is duplicated");
            if (recorded.ownership == DO_independent && !recorded.root) continue;
            const device_instance *live = session.find_device(recorded.id);
            if (!live || live->type->id.value != recorded.type_id || live->ownership != recorded.ownership ||
                live->owner_id != recorded.owner_id || live->root != recorded.root ||
                live->role_id != recorded.role_id)
                return topology_fail(error, SEK_invalid_topology, recorded.id, recorded.owner_id, recorded.type_id,
                    "recorded constructed device identity does not match");
        }

        if (!session.remove_independent_devices(error)) return false;
        std::vector<const input_record_header::recorded_device *> independent;
        for (const auto &recorded : header.devices)
            if (recorded.ownership == DO_independent && !recorded.root) independent.push_back(&recorded);
        std::sort(independent.begin(), independent.end(),
            [](const auto *left, const auto *right) { return left->id < right->id; });
        const hardware_catalog &catalog = get_hardware_catalog();
        for (const auto *recorded : independent) {
            if (!recorded->configuration.empty() || recorded->config_schema_version || recorded->config_hash)
                return topology_fail(error, SEK_invalid_topology, recorded->id, 0, recorded->type_id,
                    "peripheral configuration factory is not implemented");
            const device_type_description *type = catalog.find_device_type({recorded->type_id});
            if (!type)
                return topology_fail(error, SEK_unknown_device_type, recorded->id, 0, recorded->type_id,
                    "recorded peripheral type is not registered");
            if (!session.create_independent_device(*type, recorded->id, error)) return false;
        }
        if (!recorded_devices_match_session(header, session, error)) return false;
    }

    for (size_t index = 0; index < header.relationships.size(); index++) {
        const auto &relationship = header.relationships[index];
        if (!session.find_device(relationship.parent_id) || !session.find_device(relationship.child_id))
            return topology_fail(error, SEK_missing_device, relationship.parent_id, relationship.child_id,
                relationship.port_id, "recorded relationship references an absent device");
        for (size_t earlier = 0; earlier < index; earlier++) {
            if (same_recorded_relationship(header.relationships[earlier], relationship))
                return topology_fail(error, SEK_duplicate_relationship, relationship.parent_id, relationship.child_id,
                    relationship.port_id, "recorded relationship is duplicated");
        }
    }

    const auto relationship_recorded = [&](const device_relationship &live) {
        input_record_header::recorded_relationship candidate{
            .relation = live.relation,
            .parent_id = live.parent_id,
            .child_id = live.child_id,
            .port_id = live.port_id,
            .endpoint_id = live.endpoint_id,
        };
        return std::find_if(header.relationships.begin(), header.relationships.end(), [&](const auto &recorded) {
            return same_recorded_relationship(recorded, candidate);
        }) != header.relationships.end();
    };

    std::vector<input_record_header::recorded_relationship> remove;
    for (const device_relationship &live : session.relationships()) {
        if (relationship_recorded(live)) continue;
        remove.push_back({
            .relation = live.relation,
            .parent_id = live.parent_id,
            .child_id = live.child_id,
            .port_id = live.port_id,
            .endpoint_id = live.endpoint_id,
        });
    }
    for (const auto &relationship : remove) {
        bool removed = relationship.relation == DR_contained
            ? session.uncontain(relationship.parent_id, relationship.child_id, error)
            : session.detach(relationship.parent_id, {relationship.port_id}, relationship.child_id, error);
        if (!removed) return false;
    }

    for (const auto &relationship : header.relationships) {
        bool present = false;
        for (const device_relationship &live : session.relationships()) {
            input_record_header::recorded_relationship candidate{
                .relation = live.relation,
                .parent_id = live.parent_id,
                .child_id = live.child_id,
                .port_id = live.port_id,
                .endpoint_id = live.endpoint_id,
            };
            if (same_recorded_relationship(relationship, candidate)) {
                present = true;
                break;
            }
        }
        if (present) continue;
        bool added = relationship.relation == DR_contained
            ? session.contain(relationship.parent_id, relationship.child_id, error)
            : session.attach(relationship.parent_id, {relationship.port_id}, relationship.child_id,
                  {relationship.endpoint_id}, relationship.relation, error);
        if (!added) return false;
    }
    return session.validate(error);
}

bool input_record_apply_hardware_event(emulation_session &session, const input_record_line &event,
    session_error &error) {
    error.clear();
    bool applied = false;
    switch (event.kind) {
        case IRLK_device_attach:
            applied = event.relation == DR_contained ? session.contain(event.parent_id, event.device_id, error)
                                                     : session.attach(event.parent_id, {event.port_id}, event.device_id,
                                                           {event.endpoint_id}, event.relation, error);
            break;
        case IRLK_device_detach: {
            const device_relationship *relationship = session.find_relationship(event.parent_id, event.port_id,
                event.device_id);
            if (relationship)
                applied = relationship->relation == DR_contained
                    ? session.uncontain(event.parent_id, event.device_id, error)
                    : session.detach(event.parent_id, {event.port_id}, event.device_id, error);
            else {
                bool contained = false;
                for (const device_relationship &candidate : session.relationships()) {
                    if (candidate.relation == DR_contained && candidate.parent_id == event.parent_id &&
                        candidate.child_id == event.device_id) {
                        contained = true;
                        break;
                    }
                }
                applied = contained && session.uncontain(event.parent_id, event.device_id, error);
                if (!contained)
                    topology_fail(error, SEK_missing_relationship, event.parent_id, event.device_id, event.port_id,
                        "recorded detach relationship does not exist");
            }
            break;
        }
        case IRLK_device_create: {
            if (event.ownership != DO_independent || event.owner_id || event.root)
                return topology_fail(error, SEK_invalid_owner, event.device_id, event.owner_id, event.device_type_id,
                    "runtime factory only creates independent peripherals");
            const device_type_description *type = get_hardware_catalog().find_device_type({event.device_type_id});
            if (!type)
                return topology_fail(error, SEK_unknown_device_type, event.device_id, 0, event.device_type_id,
                    "recorded peripheral type is not registered");
            applied = session.create_independent_device(*type, event.device_id, error) != nullptr;
            break;
        }
        case IRLK_device_configure:
            return topology_fail(error, SEK_invalid_value, event.device_id, event.owner_id, event.device_type_id,
                "peripheral configuration updates are not implemented");
        case IRLK_device_remove: applied = session.remove_device(event.device_id, error); break;
        case IRLK_resource_bind:
        case IRLK_resource_unbind:
            return topology_fail(error, SEK_invalid_value, 0, 0, event.resource_slot_id,
                "resource events must be applied by the frontend");
        case IRLK_chassis_control: {
            device_interface_instance *interface = session.find_interface(event.device_id, event.interface_id);
            if (!interface || interface->kind != HID_CHASSIS || !interface->description)
                return topology_fail(error, SEK_missing_endpoint, event.device_id, 0, event.interface_id,
                    "recorded chassis interface does not exist");
            const hid_control_description *control = nullptr;
            for (const hid_control_description &candidate : interface->description->controls) {
                if (candidate.id.value == event.control_id) {
                    control = &candidate;
                    break;
                }
            }
            if (!control || (control->kind != HCK_momentary_button && control->kind != HCK_latching_switch) ||
                event.control_state > 1)
                return topology_fail(error, SEK_invalid_value, event.device_id, 0, event.control_id,
                    "recorded chassis control is not a switch or button");
            const JKEYS key = jkey_for_hid_semantic(control->semantic_id.value);
            auto *pio = static_cast<physical_io_device *>(interface->resolved_object());
            HID_digital_button *button = pio && pio->kind == HID_CHASSIS ? pio->chassis.find_button(key) : nullptr;
            if (!button)
                return topology_fail(error, SEK_missing_endpoint, event.device_id, 0, event.control_id,
                    "recorded chassis control has no live binding");
            button->state = event.control_state;
            applied = true;
            break;
        }
        case IRLK_input:
            return topology_fail(error, SEK_invalid_value, 0, 0, {}, "input line is not a hardware topology event");
    }
    return applied && session.validate(error);
}

bool input_record_chassis_event_has_semantic(const emulation_session &session, const input_record_line &event,
    catalog_id semantic_id) {
    if (event.kind != IRLK_chassis_control || !semantic_id) return false;
    const device_interface_instance *interface = session.find_interface(event.device_id, event.interface_id);
    if (!interface || interface->kind != HID_CHASSIS || !interface->description) return false;
    for (const hid_control_description &control : interface->description->controls)
        if (control.id.value == event.control_id) return control.semantic_id == semantic_id;
    return false;
}

std::vector<input_record_line> input_record_chassis_state_events(const emulation_session &session) {
    std::vector<input_record_line> events;
    for (const device_interface_instance *interface : session.interfaces(HID_CHASSIS)) {
        if (!interface->description) continue;
        auto *pio = static_cast<physical_io_device *>(interface->resolved_object());
        if (!pio || pio->kind != HID_CHASSIS) continue;
        for (const hid_control_description &control : interface->description->controls) {
            if (control.kind != HCK_momentary_button && control.kind != HCK_latching_switch) continue;
            const JKEYS key = jkey_for_hid_semantic(control.semantic_id.value);
            const HID_digital_button *button = pio->chassis.find_button(key);
            if (!button) continue;
            input_record_line event;
            event.kind = IRLK_chassis_control;
            event.device_id = interface->owner_id;
            event.interface_id = interface->id;
            event.control_id = std::string(control.id.value);
            event.control_state = button->state ? 1 : 0;
            events.push_back(std::move(event));
        }
    }
    return events;
}

std::vector<input_record_line> input_record_diff_hardware_topology(const input_record_header &before,
    const input_record_header &after) {
    std::vector<input_record_line> events;
    const auto before_device = [&](device_instance_id id) -> const input_record_header::recorded_device * {
        auto found = std::find_if(before.devices.begin(), before.devices.end(),
            [id](const auto &device) { return device.id == id; });
        return found == before.devices.end() ? nullptr : &*found;
    };
    const auto after_device = [&](device_instance_id id) -> const input_record_header::recorded_device * {
        auto found = std::find_if(after.devices.begin(), after.devices.end(),
            [id](const auto &device) { return device.id == id; });
        return found == after.devices.end() ? nullptr : &*found;
    };
    const auto device_changed = [&](device_instance_id id) {
        const auto *old_device = before_device(id);
        const auto *new_device = after_device(id);
        return old_device && new_device && old_device->type_id != new_device->type_id;
    };

    for (const auto &relationship : before.relationships) {
        bool kept = !device_changed(relationship.child_id) &&
            std::find_if(after.relationships.begin(), after.relationships.end(), [&](const auto &candidate) {
                return same_recorded_relationship(relationship, candidate);
            }) != after.relationships.end();
        if (kept) continue;
        input_record_line event;
        event.kind = IRLK_device_detach;
        event.parent_id = relationship.parent_id;
        event.device_id = relationship.child_id;
        event.port_id = relationship.port_id;
        events.push_back(std::move(event));
    }
    for (const auto &device : before.devices) {
        if (device.root) continue;
        const auto *replacement = after_device(device.id);
        if (replacement && replacement->type_id == device.type_id) continue;
        input_record_line event;
        event.kind = IRLK_device_remove;
        event.device_id = device.id;
        events.push_back(std::move(event));
    }
    for (const auto &device : after.devices) {
        if (device.root) continue;
        const auto *old_device = before_device(device.id);
        if (old_device && old_device->type_id == device.type_id) continue;
        input_record_line event;
        event.kind = IRLK_device_create;
        event.device_id = device.id;
        event.device_type_id = device.type_id;
        event.ownership = device.ownership;
        event.owner_id = device.owner_id;
        event.root = device.root;
        events.push_back(std::move(event));
    }
    for (const auto &relationship : after.relationships) {
        bool kept = !device_changed(relationship.child_id) &&
            std::find_if(before.relationships.begin(), before.relationships.end(), [&](const auto &candidate) {
                return same_recorded_relationship(relationship, candidate);
            }) != before.relationships.end();
        if (kept) continue;
        input_record_line event;
        event.kind = IRLK_device_attach;
        event.relation = relationship.relation;
        event.parent_id = relationship.parent_id;
        event.device_id = relationship.child_id;
        event.port_id = relationship.port_id;
        event.endpoint_id = relationship.endpoint_id;
        events.push_back(std::move(event));
    }
    return events;
}

bool read_input_record(const std::string &path, input_record_header &hdr,
                       std::vector<input_record_line> &body) {
    hdr = {};
    body.clear();
    std::ifstream in(path);
    if (!in) return false;
    std::string line;
    if (!std::getline(in, line)) return false;
    { std::string m = ir_trim(line); if (m != INPUT_RECORD_MAGIC && m != INPUT_RECORD_MAGIC_LEGACY) return false; }

    bool in_header = true;
    while (std::getline(in, line)) {
        std::string t = ir_trim(line);
        if (in_header) {
            if (t.empty()) { in_header = false; continue; }
            if (t[0] == '#') continue;
            size_t sp = t.find_first_of(" \t");
            std::string key = (sp == std::string::npos) ? t : t.substr(0, sp);
            std::string val = (sp == std::string::npos) ? "" : ir_trim(t.substr(sp + 1));
            if (key == "core_family") hdr.core_family = val;
            else if (key == "core_mode") hdr.core_mode = val;
            else if (key == "config_schema") {
                if (!parse_integer(val, 10, hdr.config_schema_version)) return false;
            } else if (key == "config_hash") {
                if (!parse_integer(val, 16, hdr.config_hash)) return false;
            } else if (key == "construction_hash") {
                if (!parse_integer(val, 16, hdr.construction_hash)) return false;
            } else if (key == "config") {
                std::istringstream config_stream(val);
                std::string field_id;
                std::string kind;
                if (!(config_stream >> field_id >> kind)) return false;
                configuration_assignment assignment;
                assignment.field_id = std::move(field_id);
                if (!read_configuration_value(config_stream, kind, assignment.value) || !stream_at_end(config_stream))
                    return false;
                hdr.machine_configuration.push_back(std::move(assignment));
            } else if (key == "device") {
                std::vector<std::string> fields;
                {
                    std::istringstream field_stream(val);
                    for (std::string field; field_stream >> field;) fields.push_back(std::move(field));
                }
                if (fields.size() == 7) fields.insert(fields.begin() + 5, "-");
                input_record_header::recorded_device device;
                i32 root = 0;
                if (fields.size() != 8 || !parse_integer(fields[0], 10, device.id) ||
                    !parse_integer(fields[3], 10, device.owner_id) || !parse_integer(fields[4], 10, root) ||
                    (root != 0 && root != 1) || !parse_integer(fields[6], 10, device.config_schema_version) ||
                    !parse_integer(fields[7], 16, device.config_hash))
                    return false;
                device.type_id = fields[1];
                const std::string &ownership = fields[2];
                std::string role_id = fields[5];
                if (!parse_ownership(ownership, device.ownership)) return false;
                device.root = root != 0;
                if (role_id != "-") device.role_id = std::move(role_id);
                hdr.devices.push_back(std::move(device));
            } else if (key == "device_config") {
                std::istringstream config_stream(val);
                device_instance_id device_id;
                std::string field_id;
                std::string kind;
                if (!(config_stream >> device_id >> field_id >> kind)) return false;
                auto device = std::find_if(
                        hdr.devices.begin(), hdr.devices.end(),
                        [device_id](const input_record_header::recorded_device &candidate) {
                            return candidate.id == device_id;
                        });
                if (device == hdr.devices.end()) return false;
                configuration_assignment assignment;
                assignment.field_id = std::move(field_id);
                if (!read_configuration_value(config_stream, kind, assignment.value) || !stream_at_end(config_stream))
                    return false;
                device->configuration.push_back(std::move(assignment));
            } else if (key == "relationship") {
                std::istringstream relationship_stream(val);
                input_record_header::recorded_relationship relationship;
                std::string relation;
                if (!(relationship_stream >> relation >> relationship.parent_id >> relationship.child_id >>
                        relationship.port_id >> relationship.endpoint_id) ||
                    !stream_at_end(relationship_stream))
                    return false;
                if (!parse_relation(relation, relationship.relation)) return false;
                if (relationship.port_id == "-") relationship.port_id.clear();
                if (relationship.endpoint_id == "-") relationship.endpoint_id.clear();
                hdr.relationships.push_back(std::move(relationship));
            } else if (key == "resource_binding") {
                std::istringstream binding_stream(val);
                input_record_header::recorded_resource_binding binding;
                std::string phase;
                if (!(binding_stream >> binding.slot_id >> phase >> std::quoted(binding.backing_path)) ||
                    !parse_apply_phase(phase, binding.bound_at) || binding.backing_path.empty() ||
                    !stream_at_end(binding_stream))
                    return false;
                hdr.resource_bindings.push_back(std::move(binding));
            } else if (key == "rom")
                hdr.rom = val;
            else if (key == "bios_dir") hdr.bios_dir = val;
            else if (key == "rom_crc32") {
                if (!parse_integer(val, 16, hdr.rom_crc32)) return false;
            } else if (key == "bios_crc32") {
                if (!parse_integer(val, 16, hdr.bios_crc32)) return false;
            } else if (key == "rtc_epoch") {
                if (!parse_integer(val, 10, hdr.rtc_epoch)) return false;
            } else if (key == "option") {
                size_t s2 = val.find_first_of(" \t");
                if (s2 == std::string::npos) return false;
                std::string option_key = val.substr(0, s2);
                const std::string option_value = ir_trim(val.substr(s2 + 1));
                i64 parsed = 0;
                if (!parse_integer(option_value, 10, parsed) || parsed < std::numeric_limits<i32>::min() ||
                    parsed > std::numeric_limits<i32>::max())
                    return false;
                i32 value = static_cast<i32>(parsed);
                core_option_replace_deprecated(option_key, value, true, "a recording");
                hdr.options.emplace_back(std::move(option_key), value);
            } else if (key == "vmu")
                hdr.vmu = val;
            else
                return false;
            continue;
        }

        if (t.empty() || t[0] == '#') continue;
        if (t[0] == '@') {
            std::istringstream event_stream(t);
            std::string event;
            event_stream >> event;
            input_record_line record_event;
            if (event == "@device-create") {
                std::string ownership;
                i32 root = 0;
                if (!(event_stream >> record_event.device_id >> record_event.device_type_id >> ownership >>
                        record_event.owner_id >> root) ||
                    (root != 0 && root != 1) || !parse_ownership(ownership, record_event.ownership) ||
                    !stream_at_end(event_stream))
                    return false;
                record_event.root = root != 0;
                record_event.kind = IRLK_device_create;
            } else if (event == "@device-configure") {
                std::string kind;
                if (!(event_stream >> record_event.device_id >> record_event.device_configuration.field_id >> kind) ||
                    !read_configuration_value(event_stream, kind, record_event.device_configuration.value) ||
                    !stream_at_end(event_stream))
                    return false;
                record_event.kind = IRLK_device_configure;
            } else if (event == "@device-remove") {
                if (!(event_stream >> record_event.device_id) || !stream_at_end(event_stream)) return false;
                record_event.kind = IRLK_device_remove;
            } else if (event == "@device-attach") {
                std::string relation;
                if (!(event_stream >> relation >> record_event.parent_id >> record_event.device_id >>
                        record_event.port_id >> record_event.endpoint_id) ||
                    !parse_relation(relation, record_event.relation) || !stream_at_end(event_stream))
                    return false;
                if (record_event.port_id == "-") record_event.port_id.clear();
                if (record_event.endpoint_id == "-") record_event.endpoint_id.clear();
                record_event.kind = IRLK_device_attach;
            } else if (event == "@device-detach") {
                if (!(event_stream >> record_event.parent_id >> record_event.device_id >> record_event.port_id) ||
                    !stream_at_end(event_stream))
                    return false;
                if (record_event.port_id == "-") record_event.port_id.clear();
                record_event.kind = IRLK_device_detach;
            } else if (event == "@resource-bind") {
                std::string phase;
                if (!(event_stream >> record_event.resource_slot_id >> phase >>
                        std::quoted(record_event.resource_backing_path)) ||
                    !parse_apply_phase(phase, record_event.resource_phase) ||
                    record_event.resource_backing_path.empty() || !stream_at_end(event_stream))
                    return false;
                record_event.kind = IRLK_resource_bind;
            } else if (event == "@resource-unbind") {
                if (!(event_stream >> record_event.resource_slot_id) || !stream_at_end(event_stream)) return false;
                record_event.kind = IRLK_resource_unbind;
            } else if (event == "@chassis-control") {
                if (!(event_stream >> record_event.device_id >> record_event.interface_id >> record_event.control_id >>
                        record_event.control_state) ||
                    record_event.control_state > 1 || !stream_at_end(event_stream))
                    return false;
                record_event.kind = IRLK_chassis_control;
            } else {
                return false;
            }
            body.push_back(std::move(record_event));
            continue;
        }
        std::vector<std::string> toks;
        std::istringstream iss(t);
        std::string w;
        while (iss >> w) toks.push_back(w);
        if (toks.empty()) return false;

        input_record_line rl;
        bool has_rtc = false;
        bool has_sync = false;
        while (!toks.empty()) {
            if (toks.back().rfind("rtc=", 0) == 0) {
                if (has_rtc || !parse_integer(toks.back().substr(4), 10, rl.rtc_epoch)) return false;
                has_rtc = true;
                toks.pop_back();
            } else if (toks.back().rfind("sync=", 0) == 0) {
                u64 discard;
                if (has_sync || !parse_integer(toks.back().substr(5), 16, discard)) return false;
                has_sync = true;
                toks.pop_back();
            } else break;
        }
        if (toks.empty()) return false;
        if (!parse_integer(toks.back(), 10, rl.nframes) || !rl.nframes) return false;
        toks.pop_back();

        std::string spec;
        for (size_t i = 0; i < toks.size(); i++) { if (i) spec += ' '; spec += toks[i]; }
        rl.spec = spec.empty() ? "-" : spec;
        body.push_back(rl);
    }
    return input_record_has_machine_construction(hdr);
}

void input_record_set_machine_construction(input_record_header &header,
    const machine_construction_request &request)
{
    header.core_family = request.family
            ? std::string(request.family->id.value) : std::string{};
    header.core_mode = request.mode
            ? std::string(request.mode->id.value) : std::string{};
    header.config_schema_version = request.configuration.schema_version;
    header.config_hash = request.configuration.hash;
    header.construction_hash = request.hash;
    resolved_machine_configuration saved = request.configuration;
    if (request.mode && !configuration_entries_to_save(*request.mode, request.configuration, saved.entries))
        std::fprintf(stderr, "input recording: no set of the machine's configuration fields gives its hash; the "
                             "recording keeps them all and will not replay\n");
    header.machine_configuration = configuration_assignments_from_resolved(saved);
}

bool input_record_has_machine_construction(const input_record_header &header)
{
    return !header.core_family.empty()
            && !header.core_mode.empty()
            && header.config_schema_version != 0
            && header.config_hash != 0
            && header.construction_hash != 0;
}

static bool input_record_fail(configuration_error &error,
                              configuration_error_kind kind,
                              std::string_view field_id,
                              std::string_view message)
{
    error.kind = kind;
    error.field_id = field_id;
    error.message = message;
    return false;
}

bool input_record_machine_construction_request(const input_record_header &header,
    machine_construction_request &request, configuration_error &error)
{
    error.clear();
    request = {};
    if (header.core_family.empty())
        return input_record_fail(error, CFE_unknown_family, {},
                                 "input recording has no core family");
    if (header.core_mode.empty())
        return input_record_fail(error, CFE_unknown_mode, {},
                                 "input recording has no core mode");

    const hardware_catalog &catalog = get_hardware_catalog();
    const core_mode_description *saved_mode =
            catalog.find_core_mode({header.core_mode});
    if (!saved_mode)
        return input_record_fail(error, CFE_unknown_mode, header.core_mode,
                                 "input recording references an unknown core mode");
    std::vector<std::string> texts;
    texts.reserve(header.machine_configuration.size());
    for (const configuration_assignment &assignment : header.machine_configuration)
        texts.push_back(configuration_value_text(assignment.value));
    std::vector<saved_configuration_value> values;
    for (size_t index = 0; index < texts.size(); ++index)
        values.push_back({header.machine_configuration[index].field_id, texts[index]});
    const core_mode_description &mode = saved_configuration_mode(catalog, *saved_mode, values);
    if (header.config_schema_version != mode.config_schema_version)
        return input_record_fail(error, CFE_schema_mismatch, header.core_mode,
                                 "input recording configuration schema does not match this core");
    if (!make_machine_construction_request(
                catalog, {header.core_family}, mode.id,
                header.machine_configuration, request, error))
        return false;
    if (header.config_hash && header.config_hash != request.configuration.hash)
        return input_record_fail(error, CFE_hash_mismatch, "config_hash",
                                 "input recording configuration hash does not match its values");
    if (header.construction_hash &&
        !saved_construction_hash_matches(request, header.core_mode, header.construction_hash))
        return input_record_fail(error, CFE_hash_mismatch, "construction_hash",
                                 "input recording construction hash does not match its identity");
    return true;
}

u32 input_record_token_player(std::string_view token, std::string_view &control)
{
    control = token;
    if (token.size() < 3 || (token[0] != 'p' && token[0] != 'P') || token[1] < '1' || token[1] > '9' ||
        token[2] != ':')
        return 0;
    control = token.substr(3);
    return static_cast<u32>(token[1] - '1');
}
