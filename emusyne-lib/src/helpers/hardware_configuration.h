#pragma once

#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "helpers/hardware_catalog.h"

struct configuration_value {
    config_value_kind kind{CVK_integer};
    i64 integer{};
    std::string text{};

    bool operator==(const configuration_value &other) const {
        return kind == other.kind && integer == other.integer && text == other.text;
    }
};

struct configuration_assignment {
    std::string field_id{};
    configuration_value value{};
};

struct resolved_configuration_entry {
    std::string field_id{};
    configuration_value value{};

    bool operator==(const resolved_configuration_entry &other) const = default;
};

struct resolved_machine_configuration {
    u32 schema_version{};
    std::vector<resolved_configuration_entry> entries{};
    u64 hash{};

    const resolved_configuration_entry *find(std::string_view field_id) const;
};

enum configuration_error_kind {
    CFE_none,
    CFE_invalid_id,
    CFE_unknown_family,
    CFE_unknown_mode,
    CFE_mode_mismatch,
    CFE_unknown_field,
    CFE_duplicate_field,
    CFE_inactive_field,
    CFE_kind_mismatch,
    CFE_invalid_value,
    CFE_unknown_choice,
    CFE_missing_value,
    CFE_unsupported_mode,
    CFE_schema_mismatch,
    CFE_hash_mismatch,
    CFE_device_graph,
};

struct configuration_error {
    configuration_error_kind kind{CFE_none};
    std::string field_id{};
    std::string message{};

    explicit operator bool() const { return kind != CFE_none; }
    void clear();
};

struct machine_construction_request {
    const core_family_description *family{};
    const core_mode_description *mode{};
    resolved_machine_configuration configuration{};
    u64 hash{};
};

bool configuration_fail(configuration_error &error, configuration_error_kind kind,
    std::string_view field_id, std::string_view message);
configuration_value make_boolean_value(bool value);
configuration_value make_integer_value(i64 value);
configuration_value make_choice_value(std::string_view choice_id);
configuration_value make_string_value(std::string_view value);
std::string configuration_value_text(const configuration_value &value);

const config_field_description *find_config_field(const core_mode_description &mode,
                                                  catalog_id field_id);
const config_choice_description *find_config_choice(const config_field_description &field,
                                                    catalog_id choice_id);
bool make_configuration_assignment(
        const core_mode_description &mode, catalog_id field_id,
        std::string_view text, configuration_assignment &assignment,
        configuration_error &error);

// The entries to save so that reading them back resolves to this configuration's hash. A configuration that kept
// the hash of a time before some fields were added leaves out the added fields it was not given (resolved to their
// historical choice): the entries are then all but those, the subset of the added fields at their historical choice
// whose leaving out gives the hash. False when no subset does.
bool configuration_entries_to_save(const core_mode_description &mode,
                                   const resolved_machine_configuration &configuration,
                                   std::vector<resolved_configuration_entry> &entries);
// A field added later whose value is the one it had before it existed (its historical choice).
bool at_historical_choice(const core_mode_description &mode, const resolved_configuration_entry &entry);

bool resolve_machine_configuration(const core_mode_description &mode,
                                   std::span<const configuration_assignment> assignments,
                                   resolved_machine_configuration &configuration,
                                   configuration_error &error);
bool make_machine_construction_request(const hardware_catalog &catalog, catalog_id family_id,
                                       catalog_id mode_id,
                                       std::span<const configuration_assignment> assignments,
                                       machine_construction_request &request,
                                       configuration_error &error);
bool resolved_choice_numeric_value(const core_mode_description &mode,
                                   const resolved_machine_configuration &configuration,
                                   catalog_id field_id, i64 &value,
                                   configuration_error &error);
std::vector<configuration_assignment> configuration_assignments_from_resolved(
        const resolved_machine_configuration &configuration);
struct saved_configuration_value {
    std::string_view field_id{};
    std::string_view text{};
};
const core_mode_description &saved_configuration_mode(const hardware_catalog &catalog,
    const core_mode_description &mode, std::span<const saved_configuration_value> values);
const core_mode_description *moved_configuration_origin(const hardware_catalog &catalog,
    const core_mode_description &mode);
u64 machine_construction_hash(catalog_id family_id, catalog_id mode_id, u64 configuration_hash);
bool saved_construction_hash_matches(const machine_construction_request &request,
    std::string_view saved_mode_id, u64 saved_hash);
bool configuration_dependencies_match(std::span<const config_dependency_description> dependencies,
    const resolved_machine_configuration &configuration);
std::string development_hardware_id(const core_mode_description &mode,
                                    const config_field_description &field,
                                    const config_choice_description &choice);
