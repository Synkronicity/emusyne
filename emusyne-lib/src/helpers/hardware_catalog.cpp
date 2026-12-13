#include "helpers/hardware_catalog.h"
#include "emusyne_build_config.h"

#include <cstdio>
#include <cstdlib>

#include "machines/hardware_catalog_builtin.h"
#include "helpers/physical_io.h"

void catalog_error::clear()
{
    kind = CEK_none;
    owner_id = {};
    item_id = {};
    message.clear();
}

bool catalog_id_valid(catalog_id id)
{
    if (id.empty()) return false;
    for (char ch : id.value) {
        if (ch >= 'a' && ch <= 'z') continue;
        if (ch >= '0' && ch <= '9') continue;
        if (ch == '_' || ch == '-' || ch == '.') continue;
        return false;
    }
    return true;
}

static bool fail(catalog_error &error, catalog_error_kind kind, catalog_id owner_id,
                 catalog_id item_id, std::string_view message)
{
    error.kind = kind;
    error.owner_id = owner_id;
    error.item_id = item_id;
    error.message = message;
    return false;
}

static bool validate_id(catalog_id id, catalog_id owner_id, catalog_error &error)
{
    if (id.empty()) return fail(error, CEK_empty_id, owner_id, id, "catalog ID is empty");
    if (!catalog_id_valid(id))
        return fail(error, CEK_invalid_id, owner_id, id, "catalog ID contains unsupported characters");
    return true;
}

static bool validate_port_path(std::string_view path, catalog_id owner_id, catalog_error &error)
{
    if (path.empty()) return fail(error, CEK_invalid_value, owner_id, {}, "peripheral port path is empty");
    size_t begin = 0;
    while (begin < path.size()) {
        const size_t slash = path.find('/', begin);
        const size_t end = slash == std::string_view::npos ? path.size() : slash;
        if (!validate_id({path.substr(begin, end - begin)}, owner_id, error)) return false;
        if (slash == std::string_view::npos) return true;
        begin = slash + 1;
    }
    return fail(error, CEK_invalid_value, owner_id, {}, "peripheral port path ends with a separator");
}

template<typename T>
static bool contains_id(const std::vector<const T *> &items, catalog_id id)
{
    for (const T *item : items)
        if (item->id == id) return true;
    return false;
}

template<typename T>
static bool validate_unique_ids(std::span<const T> items, catalog_id owner_id, catalog_error &error)
{
    for (size_t i = 0; i < items.size(); i++) {
        if (!validate_id(items[i].id, owner_id, error)) return false;
        for (size_t j = 0; j < i; j++) {
            if (items[i].id == items[j].id)
                return fail(error, CEK_duplicate_id, owner_id, items[i].id,
                            "catalog description contains a duplicate ID");
        }
    }
    return true;
}

static bool validate_id_list(std::span<const catalog_id> ids, catalog_id owner_id,
                             catalog_error &error)
{
    for (size_t i = 0; i < ids.size(); i++) {
        if (!validate_id(ids[i], owner_id, error)) return false;
        for (size_t j = 0; j < i; j++) {
            if (ids[i] == ids[j])
                return fail(error, CEK_duplicate_id, owner_id, ids[i],
                            "catalog description contains a duplicate ID");
        }
    }
    return true;
}

bool hardware_catalog::register_attachment_contract(const attachment_contract_description &description,
    catalog_error &error)
{
    error.clear();
    if (!validate_id(description.id, {}, error)) return false;
    if (contains_id(registered_attachment_contracts, description.id))
        return fail(error, CEK_duplicate_id, {}, description.id,
                    "attachment contract is already registered");
    registered_attachment_contracts.push_back(&description);
    return true;
}

bool hardware_catalog::register_device_type(const device_type_description &description,
                                            catalog_error &error)
{
    error.clear();
    if (!validate_id(description.id, {}, error)) return false;
    if ((description.factory.create == nullptr) != (description.factory.release == nullptr))
        return fail(error, CEK_invalid_value, description.id, {},
            "device factory must provide both create and release");
    const bool has_state_callback = description.state.serialize || description.state.deserialize;
    if (has_state_callback && !description.state)
        return fail(error, CEK_invalid_value, description.id, {},
            "device state must provide a version and both callbacks");
    if (contains_id(registered_device_types, description.id))
        return fail(error, CEK_duplicate_id, {}, description.id, "device type is already registered");
    registered_device_types.push_back(&description);
    return true;
}

bool hardware_catalog::register_core_family(const core_family_description &description,
                                            catalog_error &error)
{
    error.clear();
    if (!validate_id(description.id, {}, error)) return false;
    if (contains_id(registered_core_families, description.id))
        return fail(error, CEK_duplicate_id, {}, description.id, "core family is already registered");
    for (const core_family_description *family : registered_core_families) {
        for (const core_mode_description &registered_mode : family->modes) {
            for (const core_mode_description &mode : description.modes) {
                if (registered_mode.id == mode.id)
                    return fail(error, CEK_duplicate_id, description.id, mode.id,
                                "core mode is already registered");
            }
        }
    }
    registered_core_families.push_back(&description);
    return true;
}

const attachment_contract_description *hardware_catalog::find_attachment_contract(catalog_id id) const
{
    for (const attachment_contract_description *description : registered_attachment_contracts)
        if (description->id == id) return description;
    return nullptr;
}

const device_type_description *hardware_catalog::find_device_type(catalog_id id) const
{
    for (const device_type_description *description : registered_device_types)
        if (description->id == id) return description;
    return nullptr;
}

const core_family_description *hardware_catalog::find_core_family(catalog_id id) const
{
    for (const core_family_description *description : registered_core_families)
        if (description->id == id) return description;
    return nullptr;
}

const core_family_description *hardware_catalog::find_core_family_for_mode(catalog_id mode_id) const
{
    for (const core_family_description *family : registered_core_families)
        for (const core_mode_description &mode : family->modes)
            if (mode.id == mode_id) return family;
    return nullptr;
}

const core_mode_description *hardware_catalog::find_core_mode(catalog_id id) const
{
    for (const core_family_description *family : registered_core_families)
        for (const core_mode_description &mode : family->modes)
            if (mode.id == id) return &mode;
    return nullptr;
}

const core_mode_description *hardware_catalog::find_core_mode(jsm::systems system) const
{
    for (const core_family_description *family : registered_core_families)
        for (const core_mode_description &mode : family->modes)
            if (mode.system == system) return &mode;
    return nullptr;
}

const core_option_description *hardware_catalog::find_core_option(
    const core_mode_description &mode, catalog_id id) const {
    for (const core_option_description &option : mode.options)
        if (option.id == id) return &option;
    return nullptr;
}

const resource_description *hardware_catalog::find_resource(catalog_id device_type_id, catalog_id resource_id) const {
    const device_type_description *device = find_device_type(device_type_id);
    if (!device) return nullptr;
    for (const resource_description &resource : device->resources)
        if (resource.id == resource_id) return &resource;
    return nullptr;
}

static bool extension_equal(std::string_view left, std::string_view right) {
    if (left.size() != right.size()) return false;
    for (size_t index = 0; index < left.size(); ++index) {
        char a = left[index];
        char b = right[index];
        if (a >= 'A' && a <= 'Z') a += 'a' - 'A';
        if (b >= 'A' && b <= 'Z') b += 'a' - 'A';
        if (a != b) return false;
    }
    return true;
}

bool hardware_catalog::mode_accepts_file_extension(const core_mode_description &mode,
    std::string_view extension) const {
    for (const resource_reference_description &reference : mode.launch_resources) {
        const resource_description *resource = find_resource(reference.device_type_id, reference.resource_id);
        if (!resource) continue;
        if (resource_accepts_file_extension(*resource, extension)) return true;
    }
    return false;
}

bool hardware_catalog::resource_accepts_file_extension(const resource_description &resource,
    std::string_view extension) const {
    for (std::string_view accepted : resource.accepted_file_extensions)
        if (extension_equal(extension, accepted)) return true;
    return false;
}

const resource_reference_description *hardware_catalog::find_launch_resource(const core_mode_description &mode,
    catalog_id id) const {
    for (const resource_reference_description &reference : mode.launch_resources)
        if (reference.id == id) return &reference;
    return nullptr;
}

const resource_reference_description *
hardware_catalog::find_launch_resource_for_file_extension(const core_mode_description &mode,
    std::string_view extension) const {
    const resource_reference_description *match = nullptr;
    bool ambiguous = false;
    for (const resource_reference_description &reference : mode.launch_resources) {
        const resource_description *resource = find_resource(reference.device_type_id, reference.resource_id);
        if (!resource || !resource_accepts_file_extension(*resource, extension)) continue;
        if (match) ambiguous = true;
        match = &reference;
    }
    if (ambiguous) {
        const resource_reference_description *preferred = find_launch_resource(mode, mode.default_launch_resource_id);
        if (!preferred) return nullptr;
        const resource_description *resource = find_resource(preferred->device_type_id, preferred->resource_id);
        return resource && resource_accepts_file_extension(*resource, extension) ? preferred : nullptr;
    }
    return match;
}

const core_mode_description *hardware_catalog::find_auto_detect_mode(std::string_view extension) const {
    const core_mode_description *match = nullptr;
    for (const core_family_description *family : registered_core_families)
        for (const core_mode_description &mode : family->modes)
            for (std::string_view candidate : mode.auto_detect_file_extensions)
                if (extension_equal(extension, candidate)) {
                    if (match) return nullptr;
                    match = &mode;
                }
    return match;
}

static bool endpoint_belongs_to_device(const device_type_description &device,
                                       const device_endpoint_description &endpoint)
{
    for (const device_endpoint_description &candidate : device.endpoints)
        if (&candidate == &endpoint) return true;
    return false;
}

static bool endpoint_has_capability(const device_endpoint_description &endpoint, catalog_id capability)
{
    for (catalog_id endpoint_capability : endpoint.capabilities)
        if (endpoint_capability == capability) return true;
    return false;
}

bool hardware_catalog::attachment_compatible(const device_port_description &port,
                                             const device_type_description &device,
                                             const device_endpoint_description &endpoint) const
{
    if (!endpoint_belongs_to_device(device, endpoint)) return false;
    if (port.contract_id != endpoint.contract_id) return false;
    for (catalog_id capability : port.required_capabilities)
        if (!endpoint_has_capability(endpoint, capability)) return false;
    if (port.compatibility_validator
        && !port.compatibility_validator(port, device, endpoint)) return false;
    return true;
}

const device_endpoint_description *hardware_catalog::find_compatible_endpoint(const device_port_description &port,
    const device_type_description &device) const
{
    for (const device_endpoint_description &endpoint : device.endpoints)
        if (attachment_compatible(port, device, endpoint)) return &endpoint;
    return nullptr;
}

std::vector<attachment_compatibility> hardware_catalog::find_compatible_endpoints(
    const device_port_description &port) const
{
    std::vector<attachment_compatibility> compatible;
    for (const device_type_description *device : registered_device_types) {
        for (const device_endpoint_description &endpoint : device->endpoints) {
            if (attachment_compatible(port, *device, endpoint))
                compatible.push_back({device, &endpoint});
        }
    }
    return compatible;
}

bool hardware_catalog::bind_attachment_endpoint(const device_port_description &port,
    const device_type_description &device, const device_endpoint_description &endpoint, void *device_instance,
    attachment_endpoint_binding &binding, catalog_error &error) const
{
    error.clear();
    binding = {};
    if (!attachment_compatible(port, device, endpoint))
        return fail(error, CEK_incompatible, port.id, device.id,
                    "device endpoint is not compatible with the port");
    if (!device_instance || !endpoint.bind)
        return fail(error, CEK_bind_failed, device.id, endpoint.id,
                    "device endpoint cannot be bound");
    binding = endpoint.bind(device_instance);
    binding.description = &endpoint;
    if (!binding.object)
        return fail(error, CEK_bind_failed, device.id, endpoint.id,
                    "device endpoint returned no protocol object");
    return true;
}

static const config_choice_description *find_choice(const config_field_description &field,
                                                    catalog_id id)
{
    for (const config_choice_description &choice : field.choices)
        if (choice.id == id) return &choice;
    return nullptr;
}

static bool validate_dependency_value(const config_dependency_description &dependency,
                                      const config_field_description &field,
                                      catalog_id owner_id, catalog_error &error)
{
    switch (field.kind) {
        case CVK_boolean:
            if (!dependency.text.empty()
                || (dependency.integer != 0 && dependency.integer != 1))
                return fail(error, CEK_invalid_value, owner_id, dependency.field_id,
                            "boolean dependency value is not zero or one");
            return true;
        case CVK_integer:
            if (!dependency.text.empty())
                return fail(error, CEK_invalid_value, owner_id, dependency.field_id,
                            "integer dependency value contains text");
            if (field.has_integer_range
                && (dependency.integer < field.minimum_integer
                    || dependency.integer > field.maximum_integer))
                return fail(error, CEK_invalid_value, owner_id, dependency.field_id,
                            "integer dependency value is outside the field range");
            return true;
        case CVK_choice: {
            if (dependency.integer)
                return fail(error, CEK_invalid_value, owner_id, dependency.field_id,
                            "choice dependency value contains an integer");
            catalog_id choice_id{dependency.text};
            if (!validate_id(choice_id, owner_id, error)) return false;
            if (!find_choice(field, choice_id))
                return fail(error, CEK_missing_reference, owner_id, choice_id,
                            "dependency references an unknown choice");
            return true;
        }
        case CVK_string:
            if (dependency.integer)
                return fail(error, CEK_invalid_value, owner_id, dependency.field_id,
                            "string dependency value contains an integer");
            return true;
    }
    return fail(error, CEK_invalid_value, owner_id, dependency.field_id,
                "dependency references a field with an invalid kind");
}

static bool validate_config_fields(std::span<const config_field_description> fields,
                                   catalog_id owner_id, catalog_error &error)
{
    if (!validate_unique_ids(fields, owner_id, error)) return false;
    for (size_t field_index = 0; field_index < fields.size(); field_index++) {
        const config_field_description &field = fields[field_index];
        if (!validate_unique_ids(field.choices, field.id, error)) return false;
        if (field.kind < CVK_boolean || field.kind > CVK_string)
            return fail(error, CEK_invalid_value, owner_id, field.id,
                        "configuration field has an invalid value kind");
        if (field.kind != CVK_choice && !field.choices.empty())
            return fail(error, CEK_invalid_value, owner_id, field.id,
                        "non-choice configuration field contains choices");
        if (field.kind == CVK_choice) {
            if (field.choices.empty())
                return fail(error, CEK_invalid_value, owner_id, field.id,
                            "choice configuration field contains no choices");
            if (!validate_id(field.default_choice_id, field.id, error)) return false;
            const config_choice_description *default_choice = find_choice(field, field.default_choice_id);
            if (!default_choice)
                return fail(error, CEK_missing_reference, owner_id, field.default_choice_id,
                            "configuration default references an unknown choice");
            if (default_choice->in_development)
                return fail(error, CEK_invalid_value, owner_id, field.default_choice_id,
                            "configuration default is still in development");
            if (default_choice->retired)
                return fail(error, CEK_invalid_value, owner_id, field.default_choice_id,
                            "configuration default is retired");
            for (size_t choice_index = 0; choice_index < field.choices.size(); choice_index++) {
                for (size_t other = 0; other < choice_index; other++) {
                    if (field.choices[choice_index].value == field.choices[other].value)
                        return fail(error, CEK_duplicate_id, field.id,
                                    field.choices[choice_index].id,
                                    "configuration choices have duplicate numeric values");
                }
            }
        } else if (field.default_choice_id)
            return fail(error, CEK_invalid_value, owner_id, field.id,
                        "non-choice configuration field has a choice default");
        if (field.kind == CVK_boolean
            && field.default_integer != 0 && field.default_integer != 1)
            return fail(error, CEK_invalid_value, owner_id, field.id,
                        "boolean configuration default is not zero or one");
        if (field.kind != CVK_string && !field.default_string.empty())
            return fail(error, CEK_invalid_value, owner_id, field.id,
                        "non-string configuration field has a string default");
        if (field.kind != CVK_integer && field.has_integer_range)
            return fail(error, CEK_invalid_value, owner_id, field.id,
                        "non-integer configuration field has an integer range");
        if (field.kind == CVK_integer && field.has_integer_range) {
            if (field.maximum_integer < field.minimum_integer)
                return fail(error, CEK_invalid_value, owner_id, field.id,
                            "configuration integer range is reversed");
            if (field.default_integer < field.minimum_integer
                || field.default_integer > field.maximum_integer)
                return fail(error, CEK_invalid_value, owner_id, field.id,
                            "configuration integer default is outside the field range");
        }

        for (size_t dependency_index = 0; dependency_index < field.dependencies.size();
             dependency_index++) {
            const config_dependency_description &dependency
                    = field.dependencies[dependency_index];
            if (!validate_id(dependency.field_id, field.id, error)) return false;
            if (dependency.comparison < CDC_equal || dependency.comparison > CDC_not_equal)
                return fail(error, CEK_invalid_value, owner_id, field.id,
                            "configuration dependency has an invalid comparison");
            for (size_t other = 0; other < dependency_index; other++) {
                if (field.dependencies[other].field_id == dependency.field_id)
                    return fail(error, CEK_duplicate_id, field.id, dependency.field_id,
                                "configuration field has duplicate dependencies");
            }
            const config_field_description *dependency_field = nullptr;
            for (size_t other = 0; other < field_index; other++) {
                if (fields[other].id == dependency.field_id) {
                    dependency_field = &fields[other];
                    break;
                }
            }
            if (!dependency_field)
                return fail(error, CEK_missing_reference, field.id, dependency.field_id,
                            "configuration dependency must reference an earlier field");
            if (!validate_dependency_value(dependency, *dependency_field, field.id, error))
                return false;
        }
    }
    return true;
}

static bool validate_core_options(std::span<const core_option_description> options,
    catalog_id owner_id, catalog_error &error) {
    if (!validate_unique_ids(options, owner_id, error)) return false;
    for (const core_option_description &option : options) {
        if (option.label.empty())
            return fail(error, CEK_invalid_value, owner_id, option.id, "core option has no label");
        if (option.kind < COK_boolean || option.kind > COK_action)
            return fail(error, CEK_invalid_value, owner_id, option.id, "core option has an invalid kind");
        if (option.consumer < COC_core || option.consumer > COC_frontend)
            return fail(error, CEK_invalid_value, owner_id, option.id, "core option has an invalid consumer");
        if (option.apply_phase < CAP_construct || option.apply_phase > CAP_runtime)
            return fail(error, CEK_invalid_value, owner_id, option.id, "core option has an invalid apply phase");
        if (option.kind == COK_choice) {
            if (option.choices.empty())
                return fail(error, CEK_invalid_value, owner_id, option.id, "choice core option contains no choices");
            if (!validate_unique_ids(option.choices, option.id, error)) return false;
            bool found_default = false;
            for (size_t index = 0; index < option.choices.size(); ++index) {
                if (option.choices[index].value == option.default_integer) found_default = true;
                for (size_t prior = 0; prior < index; ++prior)
                    if (option.choices[index].value == option.choices[prior].value)
                        return fail(error, CEK_duplicate_id, option.id, option.choices[index].id,
                            "core option choices have duplicate numeric values");
            }
            if (!found_default)
                return fail(error, CEK_invalid_value, owner_id, option.id,
                    "core option default does not match a choice");
        } else if (!option.choices.empty())
            return fail(error, CEK_invalid_value, owner_id, option.id,
                "non-choice core option contains choices");
        if (option.kind == COK_boolean && option.default_integer != 0 && option.default_integer != 1)
            return fail(error, CEK_invalid_value, owner_id, option.id,
                "boolean core option default is not zero or one");
        if (option.kind == COK_action && (option.persistent || option.record))
            return fail(error, CEK_invalid_value, owner_id, option.id,
                "action core option cannot be persistent or recorded");
        if (option.required_capability_id
            && !validate_id(option.required_capability_id, option.id, error))
            return false;
    }
    return true;
}

bool hardware_catalog::validate(catalog_error &error) const
{
    error.clear();

    for (const device_type_description *device : registered_device_types) {
        if (!validate_config_fields(device->configuration, device->id, error)) return false;
        if (!validate_unique_ids(device->endpoints, device->id, error)) return false;
        if (!validate_unique_ids(device->ports, device->id, error)) return false;
        if (!validate_unique_ids(device->interfaces, device->id, error)) return false;
        if (!validate_unique_ids(device->resources, device->id, error)) return false;
        for (const resource_description &resource : device->resources) {
            for (size_t index = 0; index < resource.accepted_file_extensions.size(); ++index) {
                const std::string_view extension = resource.accepted_file_extensions[index];
                if (extension.size() < 2 || extension.front() != '.' ||
                    extension.find_first_of("/\\*?") != std::string_view::npos)
                    return fail(error, CEK_invalid_value, device->id, resource.id,
                        "resource file extension must begin with '.' and contain no path or wildcard characters");
                for (size_t prior = 0; prior < index; ++prior)
                    if (resource.accepted_file_extensions[prior] == extension)
                        return fail(error, CEK_invalid_value, device->id, resource.id,
                            "resource contains a duplicate file extension");
            }
            if (!validate_unique_ids(resource.blank_media_profiles, resource.id, error)) return false;
            if (!resource.blank_media_profiles.empty() && (resource.kind != RK_block_storage || !resource.writable))
                return fail(error, CEK_invalid_value, device->id, resource.id,
                    "blank-media profiles require writable block storage");
            if (resource.map_host_file && resource.kind != RK_block_storage)
                return fail(error, CEK_invalid_value, device->id, resource.id,
                    "mapped host backing requires block storage");
            for (const blank_media_profile_description &profile : resource.blank_media_profiles) {
                bool extension_accepted = false;
                for (std::string_view extension : resource.accepted_file_extensions)
                    if (extension == profile.file_extension) {
                        extension_accepted = true;
                        break;
                    }
                if (!extension_accepted)
                    return fail(error, CEK_invalid_value, resource.id, profile.id,
                        "blank-media profile extension is not accepted by its resource");
                if (!profile.size_bytes || !profile.sector_size || profile.size_bytes % profile.sector_size)
                    return fail(error, CEK_invalid_value, resource.id, profile.id,
                        "blank-media profile size is not sector aligned");
                if (profile.sparse && profile.fill_value)
                    return fail(error, CEK_invalid_value, resource.id, profile.id,
                        "sparse blank media must use a zero fill value");
            }
        }

        for (const device_endpoint_description &endpoint : device->endpoints) {
            if (!validate_id(endpoint.contract_id, endpoint.id, error)) return false;
            if (!validate_id_list(endpoint.capabilities, endpoint.id, error)) return false;
            if (!find_attachment_contract(endpoint.contract_id))
                return fail(error, CEK_missing_reference, device->id, endpoint.contract_id,
                            "device endpoint references an unknown attachment contract");
            if (!endpoint.bind)
                return fail(error, CEK_invalid_value, device->id, endpoint.id,
                            "device endpoint has no runtime binder");
        }
        for (const device_port_description &port : device->ports) {
            if (!validate_id(port.contract_id, port.id, error)) return false;
            if (!validate_id_list(port.required_capabilities, port.id, error)) return false;
            if (!find_attachment_contract(port.contract_id))
                return fail(error, CEK_missing_reference, device->id, port.contract_id,
                            "device port references an unknown attachment contract");
            if (port.max_occupants < port.min_occupants)
                return fail(error, CEK_invalid_value, device->id, port.id,
                            "device port maximum occupancy is less than its minimum occupancy");
            if (!port.bind)
                return fail(error, CEK_invalid_value, device->id, port.id,
                            "device port has no runtime binder");
        }
        for (const device_interface_description &interface : device->interfaces) {
            if (interface.kind <= HID_NONE || interface.kind > HID_VOICE)
                return fail(error, CEK_invalid_value, device->id, interface.id,
                            "device interface has an invalid HID classification");
            if (interface.resource_id && !find_resource(device->id, interface.resource_id))
                return fail(error, CEK_missing_reference, device->id, interface.resource_id,
                    "device interface references an unknown resource");
            if (!interface.bind)
                return fail(error, CEK_invalid_value, device->id, interface.id, "device interface has no binder");
            if (!validate_unique_ids(interface.controls, interface.id, error)) return false;
            for (const hid_control_description &control : interface.controls) {
                if (control.kind < HCK_momentary_button || control.kind > HCK_indicator)
                    return fail(error, CEK_invalid_value, interface.id, control.id, "HID control has an invalid kind");
                const bool key_interface = interface.kind == HID_KEYBOARD || interface.kind == HID_HEX_KEYPAD;
                if (key_interface && control.key_id == JK_NONE)
                    return fail(error, CEK_invalid_value, interface.id, control.id, "keyboard control has no key ID");
                if (key_interface && control.semantic_id)
                    return fail(error, CEK_invalid_value, interface.id, control.id,
                        "keyboard control has a redundant semantic ID");
                if (!key_interface && control.key_id != JK_NONE)
                    return fail(error, CEK_invalid_value, interface.id, control.id,
                        "non-keyboard control has a key ID");
                if (control.semantic_id && !validate_id(control.semantic_id, control.id, error)) return false;
            }
            if (interface.layout) {
                if (!(interface.layout->width > 0) || !(interface.layout->height > 0))
                    return fail(error, CEK_invalid_value, interface.id, {}, "HID layout has invalid dimensions");
                for (const hid_layout_item_description &item : interface.layout->items) {
                    if (!validate_id(item.control_id, interface.id, error)) return false;
                    bool found_control = false;
                    for (const hid_control_description &control : interface.controls) {
                        if (control.id == item.control_id) {
                            found_control = true;
                            break;
                        }
                    }
                    if (!found_control)
                        return fail(error, CEK_missing_reference, interface.id, item.control_id,
                            "HID layout references an unknown control");
                    if (!(item.width > 0) || !(item.height > 0) || item.x < 0 || item.y < 0 ||
                        item.x + item.width > interface.layout->width ||
                        item.y + item.height > interface.layout->height)
                        return fail(error, CEK_invalid_value, interface.id, item.control_id,
                            "HID layout item is outside its surface");
                }
            }
        }
    }

    for (const core_family_description *family : registered_core_families) {
        if (family->modes.empty())
            return fail(error, CEK_invalid_value, family->id, {},
                        "core family contains no core modes");
        if (!validate_unique_ids(family->modes, family->id, error)) return false;
        for (const core_mode_description &mode : family->modes) {
            if (!validate_id(mode.root_device_type_id, mode.id, error)) return false;
            if (!find_device_type(mode.root_device_type_id))
                return fail(error, CEK_missing_reference, mode.id, mode.root_device_type_id,
                            "core mode references an unknown root device type");
            if (mode.default_peripheral_profile) {
                const auto entries = mode.default_peripheral_profile->entries;
                for (size_t index = 0; index < entries.size(); index++) {
                    const peripheral_profile_entry_description &entry = entries[index];
                    if (!validate_port_path(entry.port_path, mode.id, error)) return false;
                    if (!validate_id(entry.device_type_id, mode.id, error)) return false;
                    const device_type_description *type = find_device_type(entry.device_type_id);
                    if (!type)
                        return fail(error, CEK_missing_reference, mode.id, entry.device_type_id, "default peripheral profile references an unknown device type");
                    if (!type->factory)
                        return fail(error, CEK_invalid_value, mode.id, entry.device_type_id, "default peripheral profile device has no factory");
                    for (size_t prior = 0; prior < index; prior++)
                        if (entries[prior].port_path == entry.port_path)
                            return fail(error, CEK_duplicate_id, mode.id, entry.device_type_id, "default peripheral profile contains a duplicate port path");
                }
            }
            if (!mode.config_schema_version)
                return fail(error, CEK_invalid_value, family->id, mode.id,
                            "core mode configuration schema version is zero");
            if (!validate_config_fields(mode.configuration, mode.id, error)) return false;
            if (!validate_core_options(mode.options, mode.id, error)) return false;
            const auto field_choice = [](const core_mode_description &owner, catalog_id field_id,
                                         catalog_id choice_id, bool &field_found) {
                field_found = false;
                for (const config_field_description &field : owner.configuration) {
                    if (field.id != field_id) continue;
                    field_found = true;
                    for (const config_choice_description &choice : field.choices)
                        if (choice.id == choice_id) return true;
                }
                return false;
            };
            for (const moved_choice_description &moved : mode.moved_choices) {
                bool field_found = false;
                if (field_choice(mode, moved.field_id, moved.choice_id, field_found) || !field_found)
                    return fail(error, CEK_invalid_value, mode.id, moved.field_id,
                                "a moved choice must name a field of its mode and a choice it no longer offers");
                const core_mode_description *target = nullptr;
                for (const core_mode_description &candidate : family->modes)
                    if (candidate.id == moved.mode_id && &candidate != &mode) target = &candidate;
                if (!target || !field_choice(*target, moved.field_id, moved.choice_id, field_found))
                    return fail(error, CEK_missing_reference, mode.id, moved.mode_id,
                                "a moved choice must name another mode of its family that offers it");
            }
            if (mode.firmware) {
                if (mode.firmware->directory_id.empty() || mode.firmware->files.empty())
                    return fail(error, CEK_invalid_value, family->id, mode.id,
                        "core mode firmware description is incomplete");
                for (size_t index = 0; index < mode.firmware->files.size(); ++index) {
                    const firmware_file_description &file = mode.firmware->files[index];
                    if (file.filename.empty() || file.label.empty() ||
                        (!file.sha256.empty() && file.sha256.size() != 64) ||
                        (!file.alternate_sha256.empty() && file.sha256.empty()) ||
                        std::any_of(file.alternate_sha256.begin(), file.alternate_sha256.end(),
                                    [](std::string_view alternate) { return alternate.size() != 64; }))
                        return fail(error, CEK_invalid_value, mode.id, {}, "core mode firmware file is invalid");
                    for (size_t prior = 0; prior < index; ++prior)
                        if (mode.firmware->files[prior].filename == file.filename)
                            return fail(error, CEK_invalid_value, mode.id, {},
                                "core mode firmware filename is duplicated");
                    for (size_t dependency_index = 0; dependency_index < file.dependencies.size(); ++dependency_index) {
                        const config_dependency_description &dependency = file.dependencies[dependency_index];
                        if (!validate_id(dependency.field_id, mode.id, error)) return false;
                        if (dependency.comparison < CDC_equal || dependency.comparison > CDC_not_equal)
                            return fail(error, CEK_invalid_value, mode.id, dependency.field_id,
                                "firmware dependency has an invalid comparison");
                        for (size_t prior = 0; prior < dependency_index; ++prior)
                            if (file.dependencies[prior].field_id == dependency.field_id)
                                return fail(error, CEK_duplicate_id, mode.id, dependency.field_id,
                                    "firmware file has duplicate dependencies");
                        const config_field_description *field = nullptr;
                        for (const config_field_description &candidate : mode.configuration)
                            if (candidate.id == dependency.field_id) {
                                field = &candidate;
                                break;
                            }
                        if (!field)
                            return fail(error, CEK_missing_reference, mode.id, dependency.field_id,
                                "firmware dependency references an unknown configuration field");
                        if (!validate_dependency_value(dependency, *field, mode.id, error)) return false;
                    }
                }
            }
            if (!validate_unique_ids(mode.launch_resources, mode.id, error)) return false;
            if (mode.default_launch_resource_id && !find_launch_resource(mode, mode.default_launch_resource_id))
                return fail(error, CEK_missing_reference, mode.id, mode.default_launch_resource_id,
                    "default launch resource is not registered by the mode");
            for (const resource_reference_description &reference : mode.launch_resources) {
                if (reference.label.empty())
                    return fail(error, CEK_invalid_value, mode.id, reference.id,
                        "core mode launch resource has no label");
                if (!validate_id(reference.device_type_id, mode.id, error) ||
                    !validate_id(reference.resource_id, mode.id, error))
                    return false;
                if (reference.owner_role_id && !validate_id(reference.owner_role_id, mode.id, error)) return false;
                const resource_description *resource = find_resource(reference.device_type_id, reference.resource_id);
                if (!resource)
                    return fail(error, CEK_missing_reference, mode.id, reference.resource_id,
                        "core mode launch resource is not registered");
                if (resource->kind != RK_media && resource->kind != RK_block_storage &&
                    resource->kind != RK_host_directory)
                    return fail(error, CEK_invalid_value, mode.id, reference.resource_id,
                        "core mode launch resource is not media or host storage");
            }
            for (const resource_reference_description &reference : mode.launch_resources) {
                const resource_description *resource = find_resource(reference.device_type_id, reference.resource_id);
                for (std::string_view extension : resource->accepted_file_extensions)
                    if (!find_launch_resource_for_file_extension(mode, extension))
                        return fail(error, CEK_invalid_value, mode.id, reference.id,
                            "ambiguous launch extension has no matching default resource");
            }
            for (std::string_view extension : mode.auto_detect_file_extensions) {
                bool accepted = false;
                for (const resource_reference_description &reference : mode.launch_resources) {
                    const resource_description *resource = find_resource(reference.device_type_id,
                        reference.resource_id);
                    for (std::string_view candidate : resource->accepted_file_extensions)
                        if (candidate == extension) {
                            accepted = true;
                            break;
                        }
                    if (accepted) break;
                }
                if (!accepted)
                    return fail(error, CEK_invalid_value, mode.id, {},
                        "auto-detected extension is not accepted by a launch resource");
            }
        }
    }

    for (size_t family_index = 0; family_index < registered_core_families.size(); ++family_index) {
        const core_family_description &family = *registered_core_families[family_index];
        for (const core_mode_description &mode : family.modes)
            for (std::string_view extension : mode.auto_detect_file_extensions)
                for (size_t other_family_index = 0; other_family_index <= family_index; ++other_family_index) {
                    const core_family_description &other_family = *registered_core_families[other_family_index];
                    for (const core_mode_description &other_mode : other_family.modes) {
                        if (&mode == &other_mode) break;
                        for (std::string_view other_extension : other_mode.auto_detect_file_extensions)
                            if (extension_equal(extension, other_extension))
                                return fail(error, CEK_invalid_value, mode.id, {},
                                    "auto-detected file extension is claimed by more than one core mode");
                    }
                }
    }

    return true;
}

std::span<const attachment_contract_description *const> hardware_catalog::attachment_contracts() const
{
    return registered_attachment_contracts;
}

std::span<const device_type_description *const> hardware_catalog::device_types() const
{
    return registered_device_types;
}

std::span<const core_family_description *const> hardware_catalog::core_families() const
{
    return registered_core_families;
}

hardware_catalog &get_hardware_catalog()
{
    static hardware_catalog catalog;
    static bool initialized = [&] {
        catalog_error error;
        if (!register_builtin_hardware(catalog, error) || !catalog.validate(error)) {
            std::fprintf(stderr, "Hardware catalog initialization failed: %s\n",
                         error.message.c_str());
            std::abort();
        }
        return true;
    }();
    return catalog;
}

bool core_mode_needs_opt_in(const core_mode_description &mode) {
    return mode.in_development && !mode.unavailable && !EMUSYNE_CORES_NAMED;
}

bool core_mode_offered(const core_mode_description &mode, bool opted_in) {
    if (mode.unavailable) return false;
    return !core_mode_needs_opt_in(mode) || opted_in || !mode.in_development;
}

std::string_view deprecated_core_option_replacement(std::string_view key) {
    if (key == "xbox_audio_dsp") return "xbox_dsp_emulation";
    if (key == "spatial_audio") return "surround_51";
    return {};
}

bool core_option_replace_deprecated(std::string &key, i32 &value, bool numeric, const char *where) {
    const std::string_view replacement = deprecated_core_option_replacement(key);
    if (replacement.empty()) return false;
    const std::string deprecated = key;
    key = replacement;
    if (deprecated == "xbox_audio_dsp") {
        if (numeric && (value == 0 || value == 1)) value = 1 - value;
        std::fprintf(stderr, "[options] %s (%s) is deprecated: its numbers read backwards (1 = the DSPs off). "
                     "Use %s (1 = emulated, 0 = off); taken as %s=%d\n", deprecated.c_str(), where,
                     key.c_str(), key.c_str(), value);
        return true;
    }
    if (numeric) {
        // "Spatial audio (5.1)": Off (0) and On (1) are 5.1 surround sound's; Automatic (2) its default, On (the
        // frontend's settings leave it unset, for the platform's default).
        if (deprecated == "spatial_audio") value = value == 0 ? 0 : 1;
    }
    std::fprintf(stderr, "[options] %s (%s) is deprecated; taken as %s=%d\n",
                 deprecated.c_str(), where, key.c_str(), value);
    return true;
}
