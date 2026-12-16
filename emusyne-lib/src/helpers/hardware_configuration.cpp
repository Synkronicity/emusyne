#include "helpers/hardware_configuration.h"

#include <charconv>
#include <utility>

bool configuration_fail(configuration_error &error, configuration_error_kind kind,
    std::string_view field_id, std::string_view message) {
    error.kind = kind;
    error.field_id = field_id;
    error.message = message;
    return false;
}

void configuration_error::clear()
{
    kind = CFE_none;
    field_id.clear();
    message.clear();
}

const resolved_configuration_entry *resolved_machine_configuration::find(
        std::string_view field_id) const
{
    for (const resolved_configuration_entry &entry : entries)
        if (entry.field_id == field_id) return &entry;
    return nullptr;
}

configuration_value make_boolean_value(bool value)
{
    return {
        .kind = CVK_boolean,
        .integer = value ? 1 : 0,
    };
}

configuration_value make_integer_value(i64 value)
{
    return {
        .kind = CVK_integer,
        .integer = value,
    };
}

configuration_value make_choice_value(std::string_view choice_id)
{
    return {
        .kind = CVK_choice,
        .text = std::string(choice_id),
    };
}

configuration_value make_string_value(std::string_view value)
{
    return {
        .kind = CVK_string,
        .text = std::string(value),
    };
}

std::string configuration_value_text(const configuration_value &value)
{
    switch (value.kind) {
        case CVK_boolean:
            return value.integer ? "true" : "false";
        case CVK_integer:
            return std::to_string(value.integer);
        case CVK_choice:
        case CVK_string:
            return value.text;
    }
    return {};
}

const config_field_description *find_config_field(const core_mode_description &mode,
                                                  catalog_id field_id)
{
    for (const config_field_description &field : mode.configuration)
        if (field.id == field_id) return &field;
    return nullptr;
}

const config_choice_description *find_config_choice(const config_field_description &field,
                                                    catalog_id choice_id)
{
    for (const config_choice_description &choice : field.choices)
        if (choice.id == choice_id) return &choice;
    return nullptr;
}

static bool value_valid(const config_field_description &field,
                        const configuration_value &value,
                        configuration_error &error);

bool make_configuration_assignment(
        const core_mode_description &mode, catalog_id field_id,
        std::string_view text, configuration_assignment &assignment,
        configuration_error &error)
{
    error.clear();
    assignment = {};
    const config_field_description *field = find_config_field(mode, field_id);
    if (!field)
        return configuration_fail(error, CFE_unknown_field, field_id.value,
                    "configuration text references an unknown field");
    assignment.field_id = field_id.value;
    switch (field->kind) {
        case CVK_boolean:
            if (text == "true" || text == "1" || text == "on")
                assignment.value = make_boolean_value(true);
            else if (text == "false" || text == "0" || text == "off")
                assignment.value = make_boolean_value(false);
            else
                return configuration_fail(error, CFE_invalid_value, field_id.value,
                            "boolean value must be true or false");
            break;
        case CVK_integer: {
            i64 value{};
            const char *begin = text.data();
            const char *end = begin + text.size();
            auto result = std::from_chars(begin, end, value);
            if (result.ec != std::errc{} || result.ptr != end)
                return configuration_fail(error, CFE_invalid_value, field_id.value,
                            "integer configuration value is invalid");
            assignment.value = make_integer_value(value);
            break;
        }
        case CVK_choice:
            assignment.value = make_choice_value(text);
            break;
        case CVK_string:
            assignment.value = make_string_value(text);
            break;
    }
    return value_valid(*field, assignment.value, error);
}

static const configuration_assignment *find_assignment(
        std::span<const configuration_assignment> assignments, std::string_view field_id)
{
    for (const configuration_assignment &assignment : assignments)
        if (assignment.field_id == field_id) return &assignment;
    return nullptr;
}

static bool value_valid(const config_field_description &field, const configuration_value &value,
                        configuration_error &error)
{
    if (value.kind != field.kind)
        return configuration_fail(error, CFE_kind_mismatch, field.id.value,
                    "configuration value kind does not match the field");
    switch (field.kind) {
        case CVK_boolean:
            if (!value.text.empty() || (value.integer != 0 && value.integer != 1))
                return configuration_fail(error, CFE_invalid_value, field.id.value,
                            "boolean configuration value is invalid");
            return true;
        case CVK_integer:
            if (!value.text.empty())
                return configuration_fail(error, CFE_invalid_value, field.id.value,
                            "integer configuration value contains text");
            if (field.has_integer_range
                && (value.integer < field.minimum_integer
                    || value.integer > field.maximum_integer))
                return configuration_fail(error, CFE_invalid_value, field.id.value,
                            "integer configuration value is outside the field range");
            return true;
        case CVK_choice: {
            catalog_id choice_id{value.text};
            if (value.integer || !catalog_id_valid(choice_id))
                return configuration_fail(error, CFE_invalid_value, field.id.value,
                            "choice configuration value is invalid");
            if (!find_config_choice(field, choice_id))
                return configuration_fail(error, CFE_unknown_choice, field.id.value,
                            "configuration choice does not exist");
            return true;
        }
        case CVK_string:
            if (value.integer)
                return configuration_fail(error, CFE_invalid_value, field.id.value,
                            "string configuration value contains an integer");
            return true;
    }
    return configuration_fail(error, CFE_invalid_value, field.id.value,
                "configuration field has an invalid value kind");
}

static configuration_value default_value(const config_field_description &field)
{
    switch (field.kind) {
        case CVK_boolean:
            return make_boolean_value(field.default_integer != 0);
        case CVK_integer:
            return make_integer_value(field.default_integer);
        case CVK_choice:
            return make_choice_value(field.default_choice_id.value);
        case CVK_string:
            return make_string_value(field.default_string);
    }
    return {};
}

static bool values_equal(const configuration_value &value,
                         const config_dependency_description &dependency)
{
    switch (value.kind) {
        case CVK_boolean:
        case CVK_integer:
            return value.integer == dependency.integer;
        case CVK_choice:
        case CVK_string:
            return value.text == dependency.text;
    }
    return false;
}

bool configuration_dependencies_match(std::span<const config_dependency_description> dependencies,
    const resolved_machine_configuration &configuration) {
    for (const config_dependency_description &dependency : dependencies) {
        const resolved_configuration_entry *entry = configuration.find(dependency.field_id.value);
        if (!entry) return false;
        bool equal = values_equal(entry->value, dependency);
        if (dependency.comparison == CDC_not_equal) equal = !equal;
        if (!equal) return false;
    }
    return true;
}

static bool field_active(const config_field_description &field, const resolved_machine_configuration &configuration) {
    return configuration_dependencies_match(field.dependencies, configuration);
}

std::string development_hardware_id(const core_mode_description &mode,
                                    const config_field_description &field,
                                    const config_choice_description &choice)
{
    std::string id(mode.id.value);
    id += '.';
    id += field.id.value;
    id += '.';
    id += choice.id.value;
    return id;
}

static void hash_byte(u64 &hash, u8 value)
{
    hash ^= value;
    hash *= 1099511628211ULL;
}

static void hash_u64(u64 &hash, u64 value)
{
    for (u32 i = 0; i < 8; i++) hash_byte(hash, static_cast<u8>(value >> (i * 8)));
}

static void hash_string(u64 &hash, std::string_view value)
{
    hash_u64(hash, value.size());
    for (char ch : value) hash_byte(hash, static_cast<u8>(ch));
}

static bool field_added_later(const core_mode_description &mode, std::string_view field_id)
{
    const config_field_description *field = find_config_field(mode, {field_id});
    return field && !field->historical_choice_id.value.empty();
}

static u64 configuration_hash(const resolved_machine_configuration &configuration,
                              const core_mode_description *legacy_mode = nullptr,
                              std::span<const configuration_assignment> assignments = {})
{
    const auto omitted = [&](const resolved_configuration_entry &entry) {
        return legacy_mode && field_added_later(*legacy_mode, entry.field_id) &&
               !find_assignment(assignments, entry.field_id);
    };
    u64 hash = 14695981039346656037ULL;
    hash_u64(hash, configuration.schema_version);
    size_t count = 0;
    for (const resolved_configuration_entry &entry : configuration.entries)
        count += !omitted(entry);
    hash_u64(hash, count);
    for (const resolved_configuration_entry &entry : configuration.entries) {
        if (omitted(entry)) continue;
        hash_string(hash, entry.field_id);
        hash_u64(hash, entry.value.kind);
        if (entry.value.kind == CVK_boolean || entry.value.kind == CVK_integer)
            hash_u64(hash, static_cast<u64>(entry.value.integer));
        else
            hash_string(hash, entry.value.text);
    }
    return hash;
}

bool at_historical_choice(const core_mode_description &mode, const resolved_configuration_entry &entry)
{
    const config_field_description *field = find_config_field(mode, {entry.field_id});
    return field && !field->historical_choice_id.value.empty() &&
           entry.value == make_choice_value(field->historical_choice_id.value);
}

bool configuration_entries_to_save(const core_mode_description &mode,
                                   const resolved_machine_configuration &configuration,
                                   std::vector<resolved_configuration_entry> &entries)
{
    entries = configuration.entries;
    if (configuration_hash(configuration) == configuration.hash) return true;
    std::vector<size_t> historical;
    for (size_t i = 0; i < configuration.entries.size(); ++i)
        if (at_historical_choice(mode, configuration.entries[i])) historical.push_back(i);
    if (historical.empty() || historical.size() > 16) return false;
    for (u32 left_out = 1; left_out < (1u << historical.size()); ++left_out) {
        std::vector<resolved_configuration_entry> kept;
        std::vector<configuration_assignment> given;
        for (size_t i = 0, h = 0; i < configuration.entries.size(); ++i) {
            const bool out = h < historical.size() && historical[h] == i && ((left_out >> h++) & 1);
            if (out) continue;
            kept.push_back(configuration.entries[i]);
            given.push_back({configuration.entries[i].field_id, configuration.entries[i].value});
        }
        if (configuration_hash(configuration, &mode, given) == configuration.hash) {
            entries = std::move(kept);
            return true;
        }
    }
    return false;
}

bool resolve_machine_configuration(const core_mode_description &mode,
                                   std::span<const configuration_assignment> assignments,
                                   resolved_machine_configuration &configuration,
                                   configuration_error &error)
{
    error.clear();
    configuration = {};
    configuration.schema_version = mode.config_schema_version;

    for (size_t i = 0; i < assignments.size(); i++) {
        const configuration_assignment &assignment = assignments[i];
        if (!catalog_id_valid({assignment.field_id}))
            return configuration_fail(error, CFE_invalid_id, assignment.field_id,
                        "configuration assignment has an invalid field ID");
        if (!find_config_field(mode, {assignment.field_id}))
            return configuration_fail(error, CFE_unknown_field, assignment.field_id,
                        "configuration assignment references an unknown field");
        for (size_t other = 0; other < i; other++) {
            if (assignments[other].field_id == assignment.field_id)
                return configuration_fail(error, CFE_duplicate_field, assignment.field_id,
                            "configuration field is assigned more than once");
        }
    }

    const auto resolve = [&](bool legacy) -> bool {
        configuration.entries.clear();
        for (const config_field_description &field : mode.configuration) {
            const configuration_assignment *assignment = find_assignment(assignments, field.id.value);
            if (!field_active(field, configuration)) {
                if (assignment)
                    return configuration_fail(error, CFE_inactive_field, field.id.value,
                                "inactive configuration field was assigned");
                continue;
            }
            configuration_value value = assignment ? assignment->value
                : legacy && !field.historical_choice_id.value.empty()
                    ? make_choice_value(field.historical_choice_id.value)
                    : default_value(field);
            if (!value_valid(field, value, error)) return false;
            configuration.entries.push_back({
                .field_id = std::string(field.id.value),
                .value = std::move(value),
            });
        }
        return true;
    };
    if (!resolve(false)) return false;
    bool legacy = !assignments.empty();
    bool unassigned_later_field = false;
    for (const resolved_configuration_entry &entry : configuration.entries) {
        const bool assigned = find_assignment(assignments, entry.field_id) != nullptr;
        if (field_added_later(mode, entry.field_id)) unassigned_later_field |= !assigned;
        else if (!assigned) legacy = false;
    }
    legacy &= unassigned_later_field;
    if (legacy && !resolve(true)) return false;

    configuration.hash = configuration_hash(configuration, legacy ? &mode : nullptr, assignments);
    return true;
}

bool make_machine_construction_request(
        const hardware_catalog &catalog, catalog_id family_id, catalog_id mode_id,
        std::span<const configuration_assignment> assignments,
        machine_construction_request &request, configuration_error &error)
{
    error.clear();
    request = {};
    const core_family_description *family = catalog.find_core_family(family_id);
    if (!family)
        return configuration_fail(error, CFE_unknown_family, family_id.value,
                    "construction request references an unknown core family");
    const core_mode_description *mode = catalog.find_core_mode(mode_id);
    if (!mode)
        return configuration_fail(error, CFE_unknown_mode, mode_id.value,
                    "construction request references an unknown core mode");
    bool mode_belongs_to_family = false;
    for (const core_mode_description &family_mode : family->modes) {
        if (&family_mode == mode) {
            mode_belongs_to_family = true;
            break;
        }
    }
    if (!mode_belongs_to_family)
        return configuration_fail(error, CFE_mode_mismatch, mode_id.value,
                    "core mode does not belong to the requested family");
    if (!resolve_machine_configuration(*mode, assignments, request.configuration, error))
        return false;

    request.family = family;
    request.mode = mode;
    request.hash = machine_construction_hash(family->id, mode->id, request.configuration.hash);
    return true;
}

u64 machine_construction_hash(catalog_id family_id, catalog_id mode_id, u64 configuration_hash)
{
    u64 hash = 14695981039346656037ULL;
    hash_string(hash, family_id.value);
    hash_string(hash, mode_id.value);
    hash_u64(hash, configuration_hash);
    return hash;
}

bool resolved_choice_numeric_value(const core_mode_description &mode,
                                   const resolved_machine_configuration &configuration,
                                   catalog_id field_id, i64 &value,
                                   configuration_error &error)
{
    error.clear();
    const config_field_description *field = find_config_field(mode, field_id);
    if (!field)
        return configuration_fail(error, CFE_unknown_field, field_id.value,
                    "resolved choice references an unknown field");
    if (field->kind != CVK_choice)
        return configuration_fail(error, CFE_kind_mismatch, field_id.value,
                    "resolved configuration field is not a choice");
    const resolved_configuration_entry *entry = configuration.find(field_id.value);
    if (!entry)
        return configuration_fail(error, CFE_missing_value, field_id.value,
                    "resolved configuration does not contain the choice");
    if (entry->value.kind != CVK_choice)
        return configuration_fail(error, CFE_kind_mismatch, field_id.value,
                    "resolved configuration value is not a choice");
    const config_choice_description *choice = find_config_choice(*field, {entry->value.text});
    if (!choice)
        return configuration_fail(error, CFE_unknown_choice, field_id.value,
                    "resolved configuration contains an unknown choice");
    value = choice->value;
    return true;
}

std::vector<configuration_assignment> configuration_assignments_from_resolved(
        const resolved_machine_configuration &configuration)
{
    std::vector<configuration_assignment> assignments;
    assignments.reserve(configuration.entries.size());
    for (const resolved_configuration_entry &entry : configuration.entries)
        assignments.push_back({
            .field_id = entry.field_id,
            .value = entry.value,
        });
    return assignments;
}

const core_mode_description &saved_configuration_mode(const hardware_catalog &catalog,
    const core_mode_description &mode, std::span<const saved_configuration_value> values)
{
    for (const moved_choice_description &moved : mode.moved_choices) {
        const saved_configuration_value *saved = nullptr;
        for (const saved_configuration_value &value : values)
            if (value.field_id == moved.field_id.value) saved = &value;
        if (!saved || saved->text != moved.choice_id.value) continue;
        if (const core_mode_description *target = catalog.find_core_mode(moved.mode_id)) return *target;
    }
    return mode;
}

const core_mode_description *moved_configuration_origin(const hardware_catalog &catalog,
    const core_mode_description &mode)
{
    const core_family_description *family = catalog.find_core_family_for_mode(mode.id);
    if (!family) return nullptr;
    for (const core_mode_description &origin : family->modes)
        for (const moved_choice_description &moved : origin.moved_choices)
            if (moved.mode_id == mode.id) return &origin;
    return nullptr;
}

bool saved_construction_hash_matches(const machine_construction_request &request,
    std::string_view saved_mode_id, u64 saved_hash)
{
    if (!request.family || !request.mode) return false;
    if (saved_hash == request.hash) return saved_mode_id == request.mode->id.value;
    if (saved_mode_id == request.mode->id.value) return false;
    const core_family_description &family = *request.family;
    for (const core_mode_description &origin : family.modes) {
        if (origin.id.value != saved_mode_id) continue;
        for (const moved_choice_description &moved : origin.moved_choices)
            if (moved.mode_id == request.mode->id)
                return saved_hash == machine_construction_hash(family.id, origin.id, request.configuration.hash);
    }
    return false;
}
