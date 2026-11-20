#pragma once

#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "helpers/hardware_catalog.h"
#include "helpers/physical_io.h"

using device_instance_destroyer = void (*)(void *device);
enum session_error_kind {
    SEK_none,
    SEK_invalid_value,
    SEK_unknown_device_type,
    SEK_missing_device,
    SEK_invalid_owner,
    SEK_duplicate_relationship,
    SEK_missing_relationship,
    SEK_missing_port,
    SEK_missing_endpoint,
    SEK_incompatible,
    SEK_port_full,
    SEK_endpoint_in_use,
    SEK_attach_failed,
    SEK_minimum_occupancy,
    SEK_device_in_use,
    SEK_duplicate_interface,
    SEK_invalid_topology,
    SEK_missing_factory,
    SEK_duplicate_factory,
    SEK_factory_failed,
    SEK_identity_conflict,
    SEK_missing_resource,
    SEK_ambiguous_resource,
    SEK_resource_phase,
    SEK_power_state,
    SEK_invalid_state,
};

enum session_power_state {
    SPS_off,
    SPS_on,
};

struct session_error {
    session_error_kind kind{SEK_none};
    device_instance_id device_id{};
    device_instance_id related_device_id{};
    std::string item_id{};
    std::string message{};

    explicit operator bool() const { return kind != SEK_none; }
    void clear();
};

struct resolved_device_control {
    const hid_control_description *description{};
    void *object{};
};

struct device_interface_instance {
    device_instance_id owner_id{};
    std::string id{};
    std::string label{};
    std::string path{};
    IO_CLASSES kind{HID_NONE};
    void *object{};
    const device_interface_description *description{};
    std::vector<resolved_device_control> controls{};

    void *resolved_object() const { return object; }
    void *resolved_control(std::string_view control_id) const {
        for (const resolved_device_control &control : controls)
            if (control.description && control.description->id.value == control_id) return control.object;
        return nullptr;
    }
};

struct device_control_instance {
    const device_interface_instance *interface{};
    const hid_control_description *control{};

    constexpr explicit operator bool() const { return interface && control; }
};

struct device_instance {
    device_instance_id id{};
    const device_type_description *type{};
    device_ownership ownership{DO_independent};
    device_instance_id owner_id{};
    std::string role_id{};
    void *object{};
    device_instance_destroyer destroy{};
    void *factory_context{};
    bool factory_created{};
    bool root{};
    bool powered{};
    std::string path{};
    std::vector<device_interface_instance> interfaces{};
};

struct device_relationship {
    device_relation relation{DR_attached};
    device_instance_id parent_id{};
    device_instance_id child_id{};
    std::string port_id{};
    std::string endpoint_id{};
    std::string path{};
    const device_port_description *port_description{};
    const device_endpoint_description *endpoint_description{};
    attachment_port_binding port_binding{};
    attachment_endpoint_binding endpoint_binding{};
};

struct resource_binding_target {
    const resource_reference_description *reference{};
    const resource_description *resource{};
    const device_instance *owner{};
    const device_interface_instance *interface{};
};

struct resource_binding_instance {
    std::string slot_id{};
    device_instance_id owner_id{};
    std::string resource_id{};
    std::string backing_path{};
    config_apply_phase bound_at{CAP_power_on};
};

struct peripheral_profile_entry {
    std::string port_path{};
    std::string device_type_id{};

    bool operator==(const peripheral_profile_entry &) const = default;
};

struct peripheral_profile {
    std::vector<peripheral_profile_entry> entries{};

    bool operator==(const peripheral_profile &) const = default;
};

struct emulation_session {
    explicit emulation_session(hardware_catalog &in_catalog);
    ~emulation_session();

    emulation_session(const emulation_session &) = delete;
    emulation_session &operator=(const emulation_session &) = delete;

    device_instance *add_root(const device_type_description &type, void *object,
                              device_instance_destroyer destroy, session_error &error);
    device_instance *add_owned_device(device_instance_id owner_id, const device_type_description &type,
        device_ownership ownership, void *object, device_instance_destroyer destroy, session_error &error,
        catalog_id role_id = {});
    device_instance *add_independent_device(const device_type_description &type, void *object,
                                            device_instance_destroyer destroy,
                                            session_error &error);
    bool register_device_factory(const device_type_description &type, void *context, session_error &error);
    bool has_device_factory(const device_type_description &type) const;
    device_instance *create_independent_device(const device_type_description &type, device_instance_id requested_id,
        session_error &error);
    bool power_on(session_error &error);
    void power_off();
    session_power_state power_state() const { return current_power_state; }
    bool remove_independent_devices(session_error &error);
    bool remove_device(device_instance_id id, session_error &error);
    bool set_port_device_type(device_instance_id parent_id, catalog_id port_id, catalog_id device_type_id,
        session_error &error);
    bool capture_peripheral_profile(device_instance_id root_id, peripheral_profile &profile,
        session_error &error) const;
    bool apply_peripheral_profile(device_instance_id root_id, const peripheral_profile &profile, session_error &error);

    bool contain(device_instance_id parent_id, device_instance_id child_id,
                 session_error &error);
    bool uncontain(device_instance_id parent_id, device_instance_id child_id,
                   session_error &error);
    bool attach(device_instance_id parent_id, catalog_id port_id, device_instance_id child_id,
                catalog_id endpoint_id, device_relation relation, session_error &error);
    bool detach(device_instance_id parent_id, catalog_id port_id, device_instance_id child_id,
                session_error &error);

    device_instance *find_device(device_instance_id id);
    const device_instance *find_device(device_instance_id id) const;
    device_interface_instance *find_interface(device_instance_id owner_id, std::string_view id);
    const device_interface_instance *find_interface(device_instance_id owner_id,
                                                    std::string_view id) const;
    const device_interface_instance *find_interface(IO_CLASSES kind, const void *object) const;
    const resource_description *find_interface_resource(const device_interface_instance &interface) const;
    const resource_description *find_interface_resource(IO_CLASSES kind, const void *object) const;
    bool resolve_launch_resource(const core_mode_description &mode, catalog_id slot_id, config_apply_phase phase,
        resource_binding_target &target, session_error &error) const;
    bool record_resource_binding(const core_mode_description &mode, catalog_id slot_id, std::string_view backing_path,
        config_apply_phase phase, session_error &error);
    bool clear_resource_binding(catalog_id slot_id, session_error &error);
    const resource_binding_instance *find_resource_binding(catalog_id slot_id) const;
    std::span<const resource_binding_instance> resource_bindings() const;
    const device_relationship *find_relationship(device_instance_id parent_id,
                                                 std::string_view port_id,
                                                 device_instance_id child_id) const;

    std::vector<device_instance *> devices();
    std::vector<const device_instance *> devices() const;
    std::vector<const device_instance *> roots() const;
    std::vector<u32> port_position(device_instance_id id) const;
    std::vector<const device_interface_instance *> interfaces(IO_CLASSES kind = HID_NONE) const;
    std::vector<physical_io_device *> physical_io_devices(IO_CLASSES kind = HID_NONE);
    std::vector<const physical_io_device *> physical_io_devices(IO_CLASSES kind = HID_NONE) const;
    device_control_instance find_control(IO_CLASSES interface_kind, catalog_id semantic_id) const;
    std::span<const device_relationship> relationships() const;
    void save_device_states(serialized_state &state) const;
    bool load_device_states(serialized_state &state, session_error &error);
    bool validate(session_error &error) const;

private:
    hardware_catalog &catalog;
    session_power_state current_power_state{SPS_off};
    device_instance_id next_device_id{1};
    std::vector<std::unique_ptr<device_instance>> owned_devices{};
    std::vector<device_relationship> live_relationships{};
    std::vector<resource_binding_instance> live_resource_bindings{};
    struct registered_device_factory {
        const device_type_description *type{};
        void *context{};
    };
    std::vector<registered_device_factory> device_factories{};

    device_instance *add_device(const device_type_description &type, device_ownership ownership,
        device_instance_id owner_id, void *object, device_instance_destroyer destroy, bool root, session_error &error,
        device_instance_id requested_id = 0, void *factory_context = nullptr, bool factory_created = false,
        catalog_id role_id = {});
    const device_port_description *find_port(const device_instance &device, catalog_id id) const;
    const device_endpoint_description *find_endpoint(const device_instance &device,
                                                     catalog_id id) const;
    u32 port_occupancy(device_instance_id parent_id, std::string_view port_id) const;
    bool containment_reaches(device_instance_id from_id, device_instance_id target_id) const;
    std::vector<device_instance *> devices_in_port_order() const;
    void detach_all();
    void destroy_all();
    void power_on_device(device_instance &device);
    void power_off_device(device_instance &device);
    void release_device(device_instance &device);
    bool remove_independent_subtree(device_instance_id id, session_error &error);
};
