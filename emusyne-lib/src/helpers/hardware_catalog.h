#pragma once

#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "helpers/enums.h"
#include "helpers/int.h"
#include "helpers/physical_io_types.h"

struct catalog_id {
    std::string_view value{};

    constexpr bool empty() const { return value.empty(); }
    constexpr explicit operator bool() const { return !empty(); }
    constexpr bool operator==(const catalog_id &other) const { return value == other.value; }
};

using device_instance_id = u64;
using scheduler_callback_id = u32;

enum device_ownership {
    DO_root,
    DO_integrated,
    DO_installed,
    DO_independent,
};

enum device_relation {
    DR_contained,
    DR_attached,
    DR_inserted,
};

enum config_apply_phase {
    CAP_construct,
    CAP_power_on,
    CAP_reset,
    CAP_runtime,
};

enum config_value_kind {
    CVK_boolean,
    CVK_integer,
    CVK_choice,
    CVK_string,
};

enum core_option_kind {
    COK_boolean,
    COK_choice,
    COK_action,
};

enum core_option_consumer {
    COC_core,
    COC_frontend,
};

enum config_dependency_comparison {
    CDC_equal,
    CDC_not_equal,
};

enum resource_kind {
    RK_firmware,
    RK_media,
    RK_buffered_storage,
    RK_block_storage,
    RK_host_directory,
    RK_rtc_source,
};

enum hid_control_kind {
    HCK_momentary_button,
    HCK_latching_switch,
    HCK_analog_axis,
    HCK_indicator,
};

enum catalog_error_kind {
    CEK_none,
    CEK_empty_id,
    CEK_invalid_id,
    CEK_duplicate_id,
    CEK_missing_reference,
    CEK_invalid_value,
    CEK_incompatible,
    CEK_bind_failed,
};

struct catalog_error {
    catalog_error_kind kind{CEK_none};
    catalog_id owner_id{};
    catalog_id item_id{};
    std::string message{};

    explicit operator bool() const { return kind != CEK_none; }
    void clear();
};

struct config_choice_description {
    catalog_id id{};
    std::string_view label{};
    i64 value{};
    bool in_development{};
    bool retired{};
};

struct config_dependency_description {
    catalog_id field_id{};
    config_dependency_comparison comparison{CDC_equal};
    i64 integer{};
    std::string_view text{};
};

struct config_field_description {
    catalog_id id{};
    std::string_view label{};
    config_value_kind kind{CVK_integer};
    config_apply_phase apply_phase{CAP_construct};
    i64 default_integer{};
    std::string_view default_string{};
    catalog_id default_choice_id{};
    bool has_integer_range{};
    i64 minimum_integer{};
    i64 maximum_integer{};
    std::span<const config_choice_description> choices{};
    std::span<const config_dependency_description> dependencies{};
    catalog_id historical_choice_id{};
    std::string_view help{}; // what a settings screen shows for it
};

struct core_option_description {
    catalog_id id{};
    std::string_view label{};
    core_option_kind kind{COK_choice};
    i64 default_integer{};
    std::span<const config_choice_description> choices{};
    core_option_consumer consumer{COC_core};
    config_apply_phase apply_phase{CAP_runtime};
    bool persistent{true};
    bool record{true};
    std::string_view category{};
    std::string_view help{};
    catalog_id required_capability_id{};
    bool has_legacy_value{false};
    i64 legacy_integer{};
    // What a settings screen tells the user who moves the option off its default.
    std::string_view leave_warning{};
};
inline i64 core_option_unrecorded_value(const core_option_description &option) {
    return option.has_legacy_value ? option.legacy_integer : option.default_integer;
}
std::string_view deprecated_core_option_replacement(std::string_view key);
bool core_option_replace_deprecated(std::string &key, i32 &value, bool numeric, const char *where);

struct attachment_contract_description {
    catalog_id id{};
    std::string_view label{};
};

struct device_endpoint_description;
struct device_port_description;
struct device_type_description;
struct physical_io_device;
struct serialized_state;

struct attachment_endpoint_binding {
    void *object{};
    const void *operations{};
    const device_endpoint_description *description{};

    explicit operator bool() const { return object && description; }
};

using attachment_endpoint_binder = attachment_endpoint_binding (*)(void *device);

struct attachment_port_operations {
    bool (*attach)(void *port, const attachment_endpoint_binding &endpoint);
    void (*detach)(void *port, const attachment_endpoint_binding &endpoint);
};

struct attachment_port_binding {
    void *object{};
    const attachment_port_operations *operations{};

    explicit operator bool() const { return object && operations && operations->attach
                                            && operations->detach; }
};

using attachment_port_binder = attachment_port_binding (*)(void *device, catalog_id port_id);
using attachment_compatibility_validator = bool (*)(const device_port_description &port,
                                                    const device_type_description &device,
                                                    const device_endpoint_description &endpoint);
using device_interface_binder = void *(*)(void *device);

struct device_factory_operations {
    void *(*create)(void *context, device_instance_id instance_id);
    void (*release)(void *context, void *device);

    constexpr explicit operator bool() const { return create && release; }
};

struct device_power_operations {
    void (*power_on)(void *device);
    void (*power_off)(void *device);
};

struct device_state_operations {
    u32 version{};
    void (*serialize)(void *device, serialized_state &state);
    bool (*deserialize)(void *device, serialized_state &state, u32 version);

    constexpr explicit operator bool() const { return version && serialize && deserialize; }
};

struct hid_control_description {
    catalog_id id{};
    std::string_view label{};
    hid_control_kind kind{HCK_momentary_button};
    JKEYS key_id{};
    catalog_id semantic_id{};
};

struct hid_layout_item_description {
    catalog_id control_id{};
    std::string_view label{};
    std::string_view shifted_label{};
    std::string_view caps_label{};
    f32 x{};
    f32 y{};
    f32 width{1};
    f32 height{1};
    bool virtual_toggle{};
};

struct hid_layout_description {
    std::string_view label{};
    f32 width{};
    f32 height{};
    std::span<const hid_layout_item_description> items{};
};

struct device_endpoint_description {
    catalog_id id{};
    catalog_id contract_id{};
    std::span<const catalog_id> capabilities{};
    attachment_endpoint_binder bind{};
};

struct device_port_description {
    catalog_id id{};
    std::string_view label{};
    catalog_id contract_id{};
    config_apply_phase attach_phase{CAP_runtime};
    u32 min_occupants{};
    u32 max_occupants{1};
    std::span<const catalog_id> required_capabilities{};
    attachment_compatibility_validator compatibility_validator{};
    attachment_port_binder bind{};
};

struct device_interface_description {
    catalog_id id{};
    std::string_view label{};
    IO_CLASSES kind{HID_NONE};
    device_interface_binder bind{};
    catalog_id resource_id{};
    std::span<const hid_control_description> controls{};
    const hid_layout_description *layout{};
};

struct blank_media_profile_description {
    catalog_id id{};
    std::string_view label{};
    std::string_view file_extension{};
    u64 size_bytes{};
    u32 sector_size{512};
    u8 fill_value{};
    bool sparse{};
};

struct resource_description {
    catalog_id id{};
    std::string_view label{};
    resource_kind kind{RK_media};
    config_apply_phase bind_phase{CAP_power_on};
    bool writable{};
    bool map_host_file{};
    bool frontend_disk{};
    std::span<const std::string_view> accepted_file_extensions{};
    std::span<const blank_media_profile_description> blank_media_profiles{};
};

struct resource_reference_description {
    catalog_id id{};
    std::string_view label{};
    catalog_id device_type_id{};
    catalog_id resource_id{};
    catalog_id owner_role_id{};
};

struct firmware_file_description {
    std::string_view filename{};
    std::string_view sha256{};
    std::string_view label{};
    bool optional{};
    bool writable{};
    std::span<const config_dependency_description> dependencies{};
    // Other dumps the file may be (another build of the same chip's contents), taken as it.
    std::span<const std::string_view> alternate_sha256{};
};

// Whether a file of this sha256 (hex, either case) is the catalog's file: its own hash or one of its alternates.
inline bool firmware_hash_accepted(const firmware_file_description &file, std::string_view sha256) {
    const auto same = [&](std::string_view known) {
        if (known.size() != sha256.size() || known.empty()) return false;
        for (size_t n = 0; n < known.size(); ++n) {
            char a = known[n], b = sha256[n];
            if (a >= 'A' && a <= 'Z') a = static_cast<char>(a - 'A' + 'a');
            if (b >= 'A' && b <= 'Z') b = static_cast<char>(b - 'A' + 'a');
            if (a != b) return false;
        }
        return true;
    };
    if (same(file.sha256)) return true;
    for (const std::string_view alternate : file.alternate_sha256)
        if (same(alternate)) return true;
    return false;
}

struct firmware_description {
    std::string_view directory_id{};
    bool allow_unknown{};
    std::span<const firmware_file_description> files{};
};

struct device_type_description {
    catalog_id id{};
    std::string_view label{};
    device_factory_operations factory{};
    device_power_operations power{};
    device_state_operations state{};
    std::span<const config_field_description> configuration{};
    std::span<const device_endpoint_description> endpoints{};
    std::span<const device_port_description> ports{};
    std::span<const device_interface_description> interfaces{};
    std::span<const resource_description> resources{};
};

struct peripheral_profile_entry_description {
    std::string_view port_path{};
    catalog_id device_type_id{};
};

struct peripheral_profile_description {
    std::span<const peripheral_profile_entry_description> entries{};
};

struct moved_choice_description {
    catalog_id field_id{};
    catalog_id choice_id{};
    catalog_id mode_id{};
};

struct core_mode_description {
    catalog_id id{};
    std::string_view label{};
    jsm::systems system{};
    catalog_id root_device_type_id{};
    bool in_development{};
    bool unavailable{};
    bool overscan{};
    u32 config_schema_version{1};
    std::span<const config_field_description> configuration{};
    std::span<const core_option_description> options{};
    const firmware_description *firmware{};
    std::span<const resource_reference_description> launch_resources{};
    catalog_id default_launch_resource_id{};
    std::span<const std::string_view> auto_detect_file_extensions{};
    const peripheral_profile_description *default_peripheral_profile{};
    std::span<const moved_choice_description> moved_choices{};
};

bool core_mode_offered(const core_mode_description &mode, bool opted_in);
bool core_mode_needs_opt_in(const core_mode_description &mode);

struct core_family_description {
    catalog_id id{};
    std::string_view label{};
    std::string_view maker{};
    std::span<const core_mode_description> modes{};
    bool computer{};
};

inline std::string_view core_family_maker(const core_family_description &family) {
    return family.maker.empty() ? family.label : family.maker;
}

// The label without its maker's name in front ("Microsoft Xbox" -> "Xbox"): for titles, which keep makers'
// names out.
inline std::string_view core_family_short_label(const core_family_description &family) {
    const std::string_view label = family.label, maker = family.maker;
    if (!maker.empty() && label.size() > maker.size() + 1 && label.starts_with(maker) && label[maker.size()] == ' ')
        return label.substr(maker.size() + 1);
    return label;
}

struct attachment_compatibility {
    const device_type_description *device{};
    const device_endpoint_description *endpoint{};
};

struct hardware_catalog {
    bool register_attachment_contract(const attachment_contract_description &description,
                                      catalog_error &error);
    bool register_device_type(const device_type_description &description, catalog_error &error);
    bool register_core_family(const core_family_description &description, catalog_error &error);
    bool validate(catalog_error &error) const;

    const attachment_contract_description *find_attachment_contract(catalog_id id) const;
    const device_type_description *find_device_type(catalog_id id) const;
    const core_family_description *find_core_family(catalog_id id) const;
    const core_family_description *find_core_family_for_mode(catalog_id mode_id) const;
    const core_mode_description *find_core_mode(catalog_id id) const;
    const core_mode_description *find_core_mode(jsm::systems system) const;
    const core_option_description *find_core_option(const core_mode_description &mode, catalog_id id) const;
    const resource_description *find_resource(catalog_id device_type_id, catalog_id resource_id) const;
    bool resource_accepts_file_extension(const resource_description &resource, std::string_view extension) const;
    bool mode_accepts_file_extension(const core_mode_description &mode, std::string_view extension) const;
    const resource_reference_description *find_launch_resource(const core_mode_description &mode, catalog_id id) const;
    const resource_reference_description *find_launch_resource_for_file_extension(const core_mode_description &mode,
        std::string_view extension) const;
    const core_mode_description *find_auto_detect_mode(std::string_view extension) const;

    bool attachment_compatible(const device_port_description &port, const device_type_description &device,
        const device_endpoint_description &endpoint) const;
    const device_endpoint_description *find_compatible_endpoint(const device_port_description &port,
        const device_type_description &device) const;
    std::vector<attachment_compatibility> find_compatible_endpoints(const device_port_description &port) const;
    bool bind_attachment_endpoint(const device_port_description &port, const device_type_description &device,
        const device_endpoint_description &endpoint, void *device_instance, attachment_endpoint_binding &binding,
        catalog_error &error) const;

    std::span<const attachment_contract_description *const> attachment_contracts() const;
    std::span<const device_type_description *const> device_types() const;
    std::span<const core_family_description *const> core_families() const;

private:
    std::vector<const attachment_contract_description *> registered_attachment_contracts{};
    std::vector<const device_type_description *> registered_device_types{};
    std::vector<const core_family_description *> registered_core_families{};
};

bool catalog_id_valid(catalog_id id);
hardware_catalog &get_hardware_catalog();

constexpr bool resource_binding_allowed_at(const resource_description &resource, config_apply_phase phase) {
    return phase <= resource.bind_phase;
}
