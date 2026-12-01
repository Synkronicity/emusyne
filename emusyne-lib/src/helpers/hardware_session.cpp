#include "helpers/hardware_session.h"

#include <algorithm>
#include <cstring>
#include <functional>

#include "helpers/serialize/serialize.h"
#include "helpers/sys_interface.h"

namespace
{

constexpr u32 device_state_section_kind = 0x48574453;

bool control_id_matches_name(std::string_view id, const char *name)
{
    if (!name) return false;
    std::string_view candidate(name);
    if (id.size() != candidate.size()) return false;
    for (size_t index = 0; index < id.size(); ++index) {
        char left = id[index];
        char right = candidate[index];
        if (left >= 'A' && left <= 'Z') left += 'a' - 'A';
        if (right >= 'A' && right <= 'Z') right += 'a' - 'A';
        if (left != right) return false;
    }
    return true;
}

void resolve_interface_controls(device_interface_instance &interface)
{
    if (!interface.description || interface.kind != HID_CONTROLLER) return;
    auto *pio = static_cast<physical_io_device *>(interface.object);
    if (!pio || pio->kind != HID_CONTROLLER) return;

    for (const hid_control_description &description : interface.description->controls) {
        void *object = nullptr;
        if (description.kind == HCK_analog_axis) {
            for (HID_analog_axis &axis : pio->controller.analog_axes)
                if (control_id_matches_name(description.id.value, axis.name)) {
                    object = &axis;
                    break;
                }
        } else {
            for (HID_digital_button &button : pio->controller.digital_buttons)
                if (control_id_matches_name(description.id.value, button.name)) {
                    object = &button;
                    break;
            }
            if (!object) {
                const JKEYS key = jkey_for_hid_semantic(description.semantic_id.value);
                if (key != JK_NONE)
                    for (HID_digital_button &button : pio->controller.digital_buttons)
                        if (button.common_id == key) {
                            object = &button;
                            break;
                        }
            }
        }
        interface.controls.push_back({.description = &description, .object = object});
    }
}

}

void session_error::clear()
{
    kind = SEK_none;
    device_id = 0;
    related_device_id = 0;
    item_id.clear();
    message.clear();
}

static bool fail(session_error &error, session_error_kind kind, device_instance_id device_id,
                 device_instance_id related_device_id, std::string_view item_id,
                 std::string_view message)
{
    error.kind = kind;
    error.device_id = device_id;
    error.related_device_id = related_device_id;
    error.item_id = item_id;
    error.message = message;
    return false;
}

static std::string device_path(device_instance_id id)
{
    return "/devices/" + std::to_string(id);
}

static std::string interface_path(device_instance_id owner_id, std::string_view id)
{
    return device_path(owner_id) + "/interfaces/" + std::string(id);
}

static std::string containment_path(device_instance_id parent_id, device_instance_id child_id)
{
    return device_path(parent_id) + "/contained/" + std::to_string(child_id);
}

static std::string attachment_path(device_instance_id parent_id, std::string_view port_id,
                                   device_instance_id child_id)
{
    return device_path(parent_id) + "/ports/" + std::string(port_id) + "/"
           + std::to_string(child_id);
}

emulation_session::emulation_session(hardware_catalog &in_catalog) :
    catalog(in_catalog)
{
}

emulation_session::~emulation_session()
{
    power_off();
    detach_all();
    destroy_all();
}

device_instance *emulation_session::add_device(const device_type_description &type, device_ownership ownership,
    device_instance_id owner_id, void *object, device_instance_destroyer destroy, bool root, session_error &error,
    device_instance_id requested_id, void *factory_context, bool factory_created, catalog_id role_id) {
    error.clear();
    if (catalog.find_device_type(type.id) != &type) {
        fail(error, SEK_unknown_device_type, 0, 0, type.id.value,
             "device type is not registered in this catalog");
        return nullptr;
    }
    if (!object) {
        fail(error, SEK_invalid_value, 0, 0, type.id.value, "device object is null");
        return nullptr;
    }
    if (role_id && !catalog_id_valid(role_id)) {
        fail(error, SEK_invalid_value, 0, owner_id, role_id.value, "device role ID is invalid");
        return nullptr;
    }
    if (role_id)
        for (const std::unique_ptr<device_instance> &device : owned_devices)
            if (device->role_id == role_id.value) {
                fail(error, SEK_identity_conflict, device->id, owner_id, role_id.value,
                    "device role ID is already in use");
                return nullptr;
            }
    if (root && owner_id) {
        fail(error, SEK_invalid_owner, 0, owner_id, {}, "root device has an owner");
        return nullptr;
    }
    if (!root && ownership == DO_independent && owner_id) {
        fail(error, SEK_invalid_owner, 0, owner_id, {}, "independent device has an owner");
        return nullptr;
    }
    if (!root && ownership != DO_independent && !find_device(owner_id)) {
        fail(error, SEK_missing_device, 0, owner_id, {}, "device owner does not exist");
        return nullptr;
    }
    if (requested_id && find_device(requested_id)) {
        fail(error, SEK_identity_conflict, requested_id, 0, type.id.value,
            "requested device instance ID is already in use");
        return nullptr;
    }

    auto instance = std::make_unique<device_instance>();
    instance->id = requested_id ? requested_id : next_device_id;
    instance->type = &type;
    instance->ownership = ownership;
    instance->owner_id = owner_id;
    instance->role_id = std::string(role_id.value);
    instance->object = object;
    instance->destroy = destroy;
    instance->factory_context = factory_context;
    instance->factory_created = factory_created;
    instance->root = root;
    instance->path = device_path(instance->id);

    for (const device_interface_description &description : type.interfaces) {
        void *interface_object = description.bind(object);
        if (!interface_object) {
            fail(error, SEK_invalid_value, instance->id, 0, description.id.value,
                 "device interface binder returned null");
            return nullptr;
        }
        auto *pio = static_cast<physical_io_device *>(interface_object);
        if (pio->kind != description.kind) {
            fail(error, SEK_invalid_value, instance->id, 0, description.id.value, "device interface HID classification does not match its catalog description");
            return nullptr;
        }
        device_interface_instance interface{
            .owner_id = instance->id,
            .id = std::string(description.id.value),
            .label = std::string(description.label),
            .path = interface_path(instance->id, description.id.value),
            .kind = description.kind,
            .object = interface_object,
            .description = &description,
        };
        resolve_interface_controls(interface);
        instance->interfaces.push_back(std::move(interface));
    }

    next_device_id = std::max(next_device_id, instance->id + 1);
    owned_devices.push_back(std::move(instance));
    return owned_devices.back().get();
}

device_instance *emulation_session::add_root(const device_type_description &type, void *object,
                                             device_instance_destroyer destroy,
                                             session_error &error)
{
    return add_device(type, DO_root, 0, object, destroy, true, error);
}

device_instance *emulation_session::add_owned_device(device_instance_id owner_id, const device_type_description &type,
    device_ownership ownership, void *object, device_instance_destroyer destroy, session_error &error,
    catalog_id role_id) {
    if (ownership == DO_root || ownership == DO_independent) {
        fail(error, SEK_invalid_owner, 0, owner_id, {}, "owned device ownership is invalid");
        return nullptr;
    }
    return add_device(type, ownership, owner_id, object, destroy, false, error, 0, nullptr, false, role_id);
}

device_instance *emulation_session::add_independent_device(const device_type_description &type,
                                                           void *object,
                                                           device_instance_destroyer destroy,
                                                           session_error &error)
{
    return add_device(type, DO_independent, 0, object, destroy, false, error);
}

bool emulation_session::register_device_factory(const device_type_description &type, void *context,
    session_error &error) {
    error.clear();
    if (catalog.find_device_type(type.id) != &type)
        return fail(error, SEK_unknown_device_type, 0, 0, type.id.value, "device factory type is not registered");
    if (!type.factory) return fail(error, SEK_missing_factory, 0, 0, type.id.value, "device type has no factory");
    for (const registered_device_factory &factory : device_factories)
        if (factory.type == &type && factory.context == context)
            return fail(error, SEK_duplicate_factory, 0, 0, type.id.value,
                "device factory context is already registered");
    device_factories.push_back({
        .type = &type,
        .context = context,
    });
    return true;
}

bool emulation_session::has_device_factory(const device_type_description &type) const {
    for (const registered_device_factory &factory : device_factories)
        if (factory.type == &type) return true;
    return false;
}

device_instance *emulation_session::create_independent_device(const device_type_description &type,
    device_instance_id requested_id, session_error &error) {
    error.clear();
    if (!type.factory) {
        fail(error, SEK_missing_factory, requested_id, 0, type.id.value, "device type has no factory");
        return nullptr;
    }
    for (const registered_device_factory &factory : device_factories) {
        if (factory.type != &type) continue;
        const device_instance_id instance_id = requested_id ? requested_id : next_device_id;
        void *object = type.factory.create(factory.context, instance_id);
        if (!object) continue;
        device_instance *instance = add_device(type, DO_independent, 0, object, nullptr, false, error, requested_id, factory.context, true);
        if (instance) return instance;
        type.factory.release(factory.context, object);
        return nullptr;
    }
    if (!has_device_factory(type)) {
        const device_instance_id instance_id = requested_id ? requested_id : next_device_id;
        void *object = type.factory.create(nullptr, instance_id);
        if (object) {
            device_instance *instance = add_device(type, DO_independent, 0, object, nullptr, false, error, requested_id, nullptr, true);
            if (instance) return instance;
            type.factory.release(nullptr, object);
            return nullptr;
        }
    }
    fail(error, SEK_factory_failed, requested_id, 0, type.id.value, "no registered factory could create the device");
    return nullptr;
}

void emulation_session::power_on_device(device_instance &device) {
    if (device.powered) return;
    if (device.root) {
        static_cast<jsm_system *>(device.object)->power_on();
    } else if (device.type->power.power_on) {
        device.type->power.power_on(device.object);
    }
    device.powered = true;
}

void emulation_session::power_off_device(device_instance &device) {
    if (!device.powered) return;
    if (device.root) {
        static_cast<jsm_system *>(device.object)->power_off();
    } else if (device.type->power.power_off) {
        device.type->power.power_off(device.object);
    }
    device.powered = false;
}

bool emulation_session::power_on(session_error &error) {
    error.clear();
    if (current_power_state != SPS_off)
        return fail(error, SEK_power_state, 0, 0, {}, "emulation session is already powered on");
    if (!validate(error)) return false;

    for (const std::unique_ptr<device_instance> &device : owned_devices)
        if (!device->root) power_on_device(*device);
    for (const std::unique_ptr<device_instance> &device : owned_devices)
        if (device->root) power_on_device(*device);
    current_power_state = SPS_on;
    return true;
}

void emulation_session::power_off() {
    if (current_power_state == SPS_off) return;
    for (auto device = owned_devices.rbegin(); device != owned_devices.rend(); ++device)
        if ((*device)->root) power_off_device(**device);
    for (auto device = owned_devices.rbegin(); device != owned_devices.rend(); ++device)
        if (!(*device)->root) power_off_device(**device);
    current_power_state = SPS_off;
}

device_instance *emulation_session::find_device(device_instance_id id)
{
    for (const std::unique_ptr<device_instance> &device : owned_devices)
        if (device->id == id) return device.get();
    return nullptr;
}

const device_instance *emulation_session::find_device(device_instance_id id) const
{
    for (const std::unique_ptr<device_instance> &device : owned_devices)
        if (device->id == id) return device.get();
    return nullptr;
}

device_interface_instance *emulation_session::find_interface(device_instance_id owner_id,
                                                             std::string_view id)
{
    device_instance *owner = find_device(owner_id);
    if (!owner) return nullptr;
    for (device_interface_instance &interface : owner->interfaces)
        if (interface.id == id) return &interface;
    return nullptr;
}

const device_interface_instance *emulation_session::find_interface(device_instance_id owner_id,
                                                                   std::string_view id) const
{
    const device_instance *owner = find_device(owner_id);
    if (!owner) return nullptr;
    for (const device_interface_instance &interface : owner->interfaces)
        if (interface.id == id) return &interface;
    return nullptr;
}

const device_interface_instance *emulation_session::find_interface(IO_CLASSES kind, const void *object) const {
    for (const device_interface_instance *interface : interfaces(kind))
        if (interface->resolved_object() == object) return interface;
    return nullptr;
}

const resource_description *emulation_session::find_interface_resource(const device_interface_instance &interface)
    const {
    if (!interface.description || !interface.description->resource_id) return nullptr;
    const device_instance *owner = find_device(interface.owner_id);
    if (!owner || !owner->type) return nullptr;
    return catalog.find_resource(owner->type->id, interface.description->resource_id);
}

const resource_description *emulation_session::find_interface_resource(IO_CLASSES kind, const void *object) const {
    const device_interface_instance *interface = find_interface(kind, object);
    return interface ? find_interface_resource(*interface) : nullptr;
}

bool emulation_session::resolve_launch_resource(const core_mode_description &mode, catalog_id slot_id,
    config_apply_phase phase, resource_binding_target &target, session_error &error) const {
    error.clear();
    target = {};
    if (catalog.find_core_mode(mode.id) != &mode)
        return fail(error, SEK_invalid_value, 0, 0, mode.id.value, "resource mode is not registered");
    const resource_reference_description *reference = catalog.find_launch_resource(mode, slot_id);
    if (!reference)
        return fail(error, SEK_missing_resource, 0, 0, slot_id.value, "launch resource slot does not exist");
    const resource_description *resource = catalog.find_resource(reference->device_type_id, reference->resource_id);
    if (!resource)
        return fail(error, SEK_missing_resource, 0, 0, reference->resource_id.value,
            "launch resource description does not exist");
    if (!resource_binding_allowed_at(*resource, phase))
        return fail(error, SEK_resource_phase, 0, 0, slot_id.value, "resource cannot be rebound in this machine phase");

    const device_instance *owner = nullptr;
    for (const std::unique_ptr<device_instance> &device : owned_devices) {
        if (device->type->id != reference->device_type_id) continue;
        if (reference->owner_role_id && device->role_id != reference->owner_role_id.value) continue;
        if (owner)
            return fail(error, SEK_ambiguous_resource, owner->id, device->id, slot_id.value,
                "launch resource matches more than one live device");
        owner = device.get();
    }
    if (!owner)
        return fail(error, SEK_missing_device, 0, 0, reference->device_type_id.value,
            "launch resource owner is not installed");

    const device_interface_instance *interface = nullptr;
    for (const device_interface_instance &candidate : owner->interfaces) {
        if (!candidate.description || candidate.description->resource_id != reference->resource_id) continue;
        if (interface)
            return fail(error, SEK_ambiguous_resource, owner->id, 0, slot_id.value,
                "launch resource has more than one live interface");
        interface = &candidate;
    }
    if (!interface)
        return fail(error, SEK_missing_resource, owner->id, 0, slot_id.value, "launch resource has no live interface");

    target = {
        .reference = reference,
        .resource = resource,
        .owner = owner,
        .interface = interface,
    };
    return true;
}

bool emulation_session::record_resource_binding(const core_mode_description &mode, catalog_id slot_id,
    std::string_view backing_path, config_apply_phase phase, session_error &error) {
    if (backing_path.empty())
        return fail(error, SEK_invalid_value, 0, 0, slot_id.value, "resource backing path is empty");
    resource_binding_target target;
    if (!resolve_launch_resource(mode, slot_id, phase, target, error)) return false;
    if (current_power_state == SPS_on && target.resource->bind_phase == CAP_power_on)
        return fail(error, SEK_power_state, target.owner->id, 0, slot_id.value, "power-on resource cannot be changed while the session is powered");
    for (resource_binding_instance &binding : live_resource_bindings) {
        if (binding.slot_id != slot_id.value) continue;
        binding.owner_id = target.owner->id;
        binding.resource_id = target.resource->id.value;
        binding.backing_path = backing_path;
        binding.bound_at = phase;
        return true;
    }
    live_resource_bindings.push_back({
        .slot_id = std::string(slot_id.value),
        .owner_id = target.owner->id,
        .resource_id = std::string(target.resource->id.value),
        .backing_path = std::string(backing_path),
        .bound_at = phase,
    });
    return true;
}

bool emulation_session::clear_resource_binding(catalog_id slot_id, session_error &error) {
    error.clear();
    for (auto binding = live_resource_bindings.begin(); binding != live_resource_bindings.end(); ++binding) {
        if (binding->slot_id != slot_id.value) continue;
        const device_instance *owner = find_device(binding->owner_id);
        const resource_description *resource = owner
            ? catalog.find_resource(owner->type->id, {binding->resource_id})
            : nullptr;
        if (current_power_state == SPS_on && resource && resource->bind_phase == CAP_power_on)
            return fail(error, SEK_power_state, binding->owner_id, 0, slot_id.value, "power-on resource cannot be removed while the session is powered");
        live_resource_bindings.erase(binding);
        return true;
    }
    return true;
}

const resource_binding_instance *emulation_session::find_resource_binding(catalog_id slot_id) const {
    for (const resource_binding_instance &binding : live_resource_bindings)
        if (binding.slot_id == slot_id.value) return &binding;
    return nullptr;
}

std::span<const resource_binding_instance> emulation_session::resource_bindings() const {
    return live_resource_bindings;
}

const device_port_description *emulation_session::find_port(const device_instance &device,
                                                            catalog_id id) const
{
    for (const device_port_description &port : device.type->ports)
        if (port.id == id) return &port;
    return nullptr;
}

const device_endpoint_description *emulation_session::find_endpoint(const device_instance &device,
    catalog_id id) const
{
    for (const device_endpoint_description &endpoint : device.type->endpoints)
        if (endpoint.id == id) return &endpoint;
    return nullptr;
}

u32 emulation_session::port_occupancy(device_instance_id parent_id, std::string_view port_id) const
{
    u32 count = 0;
    for (const device_relationship &relationship : live_relationships) {
        if (relationship.relation == DR_contained) continue;
        if (relationship.parent_id == parent_id && relationship.port_id == port_id) count++;
    }
    return count;
}

bool emulation_session::containment_reaches(device_instance_id from_id,
                                            device_instance_id target_id) const
{
    std::vector<device_instance_id> pending{from_id};
    std::vector<device_instance_id> visited;
    while (!pending.empty()) {
        device_instance_id current = pending.back();
        pending.pop_back();
        if (current == target_id) return true;
        if (std::find(visited.begin(), visited.end(), current) != visited.end()) continue;
        visited.push_back(current);
        for (const device_relationship &relationship : live_relationships) {
            if (relationship.relation == DR_contained && relationship.parent_id == current)
                pending.push_back(relationship.child_id);
        }
    }
    return false;
}

bool emulation_session::contain(device_instance_id parent_id, device_instance_id child_id,
                                session_error &error)
{
    error.clear();
    if (!find_device(parent_id))
        return fail(error, SEK_missing_device, parent_id, child_id, {}, "container does not exist");
    if (!find_device(child_id))
        return fail(error, SEK_missing_device, child_id, parent_id, {}, "contained device does not exist");
    if (parent_id == child_id || containment_reaches(child_id, parent_id))
        return fail(error, SEK_invalid_topology, parent_id, child_id, {},
                    "containment would create a cycle");
    for (const device_relationship &relationship : live_relationships) {
        if (relationship.relation == DR_contained && relationship.parent_id == parent_id
            && relationship.child_id == child_id)
            return fail(error, SEK_duplicate_relationship, parent_id, child_id, {},
                        "containment relationship already exists");
    }
    live_relationships.push_back({
        .relation = DR_contained,
        .parent_id = parent_id,
        .child_id = child_id,
        .path = containment_path(parent_id, child_id),
    });
    return true;
}

bool emulation_session::uncontain(device_instance_id parent_id, device_instance_id child_id,
                                  session_error &error)
{
    error.clear();
    for (auto relationship = live_relationships.begin(); relationship != live_relationships.end();
         ++relationship) {
        if (relationship->relation != DR_contained || relationship->parent_id != parent_id
            || relationship->child_id != child_id) continue;
        live_relationships.erase(relationship);
        return true;
    }
    return fail(error, SEK_missing_relationship, parent_id, child_id, {},
                "containment relationship does not exist");
}

bool emulation_session::attach(device_instance_id parent_id, catalog_id port_id,
                               device_instance_id child_id, catalog_id endpoint_id,
                               device_relation relation, session_error &error)
{
    error.clear();
    if (relation != DR_attached && relation != DR_inserted)
        return fail(error, SEK_invalid_value, parent_id, child_id, port_id.value,
                    "attachment relation is invalid");

    device_instance *parent = find_device(parent_id);
    device_instance *child = find_device(child_id);
    if (!parent)
        return fail(error, SEK_missing_device, parent_id, child_id, port_id.value,
                    "port owner does not exist");
    if (!child)
        return fail(error, SEK_missing_device, child_id, parent_id, endpoint_id.value,
                    "attached device does not exist");
    if (parent == child)
        return fail(error, SEK_invalid_topology, parent_id, child_id, port_id.value,
                    "device cannot attach to itself");

    const device_port_description *port = find_port(*parent, port_id);
    if (!port)
        return fail(error, SEK_missing_port, parent_id, child_id, port_id.value,
                    "device port does not exist");
    if (current_power_state == SPS_on && port->attach_phase != CAP_runtime)
        return fail(error, SEK_power_state, parent_id, child_id, port_id.value, "device port cannot be changed while the session is powered");
    if (port_occupancy(parent_id, port_id.value) >= port->max_occupants)
        return fail(error, SEK_port_full, parent_id, child_id, port_id.value,
                    "device port is full");

    const device_endpoint_description *endpoint = endpoint_id
            ? find_endpoint(*child, endpoint_id)
            : catalog.find_compatible_endpoint(*port, *child->type);
    if (!endpoint)
        return fail(error, SEK_missing_endpoint, child_id, parent_id, endpoint_id.value,
                    "compatible device endpoint does not exist");
    if (!catalog.attachment_compatible(*port, *child->type, *endpoint))
        return fail(error, SEK_incompatible, parent_id, child_id, endpoint->id.value,
                    "device endpoint is incompatible with the port");

    for (const device_relationship &relationship : live_relationships) {
        if (relationship.relation == DR_contained) continue;
        if (relationship.child_id == child_id && relationship.endpoint_id == endpoint->id.value)
            return fail(error, SEK_endpoint_in_use, child_id, parent_id, endpoint->id.value,
                        "device endpoint is already attached");
    }

    catalog_error catalog_bind_error;
    attachment_endpoint_binding endpoint_binding;
    if (!catalog.bind_attachment_endpoint(*port, *child->type, *endpoint, child->object,
                                          endpoint_binding, catalog_bind_error)) {
        session_error_kind kind = catalog_bind_error.kind == CEK_incompatible
                ? SEK_incompatible : SEK_attach_failed;
        return fail(error, kind, parent_id, child_id, endpoint->id.value,
                    catalog_bind_error.message);
    }

    attachment_port_binding port_binding = port->bind
            ? port->bind(parent->object, port->id) : attachment_port_binding{};
    if (!port_binding)
        return fail(error, SEK_attach_failed, parent_id, child_id, port->id.value,
                    "device port cannot be bound");

    live_relationships.push_back({
        .relation = relation,
        .parent_id = parent_id,
        .child_id = child_id,
        .port_id = std::string(port->id.value),
        .endpoint_id = std::string(endpoint->id.value),
        .path = attachment_path(parent_id, port->id.value, child_id),
        .port_description = port,
        .endpoint_description = endpoint,
        .port_binding = port_binding,
        .endpoint_binding = endpoint_binding,
    });
    if (!port_binding.operations->attach(port_binding.object, endpoint_binding)) {
        port_binding.operations->detach(port_binding.object, endpoint_binding);
        live_relationships.pop_back();
        return fail(error, SEK_attach_failed, parent_id, child_id, port->id.value,
                    "device port rejected the attachment");
    }
    if (current_power_state == SPS_on) power_on_device(*child);
    return true;
}

const device_relationship *emulation_session::find_relationship(device_instance_id parent_id,
    std::string_view port_id, device_instance_id child_id) const
{
    for (const device_relationship &relationship : live_relationships) {
        if (relationship.parent_id == parent_id && relationship.port_id == port_id
            && relationship.child_id == child_id) return &relationship;
    }
    return nullptr;
}

bool emulation_session::detach(device_instance_id parent_id, catalog_id port_id,
                               device_instance_id child_id, session_error &error)
{
    error.clear();
    for (auto relationship = live_relationships.begin(); relationship != live_relationships.end();
         ++relationship) {
        if (relationship->relation == DR_contained || relationship->parent_id != parent_id
            || relationship->port_id != port_id.value || relationship->child_id != child_id) continue;
        if (port_occupancy(parent_id, port_id.value)
            <= relationship->port_description->min_occupants)
            return fail(error, SEK_minimum_occupancy, parent_id, child_id, port_id.value,
                        "device port minimum occupancy would be violated");
        if (current_power_state == SPS_on && relationship->port_description->attach_phase != CAP_runtime)
            return fail(error, SEK_power_state, parent_id, child_id, port_id.value, "device port cannot be changed while the session is powered");
        device_instance *child = find_device(child_id);
        if (child && current_power_state == SPS_on) power_off_device(*child);
        relationship->port_binding.operations->detach(relationship->port_binding.object,
                                                      relationship->endpoint_binding);
        live_relationships.erase(relationship);
        return true;
    }
    return fail(error, SEK_missing_relationship, parent_id, child_id, port_id.value,
                "attachment relationship does not exist");
}

bool emulation_session::remove_device(device_instance_id id, session_error &error)
{
    error.clear();
    for (const std::unique_ptr<device_instance> &device : owned_devices) {
        if (device->owner_id == id)
            return fail(error, SEK_device_in_use, id, device->id, {},
                        "device owns another device");
    }
    for (const device_relationship &relationship : live_relationships) {
        if (relationship.parent_id == id || relationship.child_id == id)
            return fail(error, SEK_device_in_use, id, 0, relationship.path,
                        "device participates in a live relationship");
    }
    for (auto device = owned_devices.begin(); device != owned_devices.end(); ++device) {
        if ((*device)->id != id) continue;
        power_off_device(**device);
        release_device(**device);
        owned_devices.erase(device);
        return true;
    }
    return fail(error, SEK_missing_device, id, 0, {}, "device does not exist");
}

bool emulation_session::remove_independent_subtree(device_instance_id id, session_error &error) {
    device_instance *device = find_device(id);
    if (!device) return fail(error, SEK_missing_device, id, 0, {}, "device does not exist");
    if (device->ownership != DO_independent)
        return fail(error, SEK_invalid_owner, id, device->owner_id, {},
            "only an independent peripheral can be removed");

    while (true) {
        const device_relationship *outgoing = nullptr;
        for (const device_relationship &relationship : live_relationships)
            if (relationship.parent_id == id) {
                outgoing = &relationship;
                break;
            }
        if (!outgoing) break;

        const device_relation relation = outgoing->relation;
        const device_instance_id child_id = outgoing->child_id;
        const std::string port_id = outgoing->port_id;
        const device_instance *child = find_device(child_id);
        const bool remove_child = child && child->ownership == DO_independent;
        if (relation == DR_contained) {
            if (!uncontain(id, child_id, error)) return false;
        } else if (!detach(id, {port_id}, child_id, error)) {
            return false;
        }
        if (remove_child && !remove_independent_subtree(child_id, error)) return false;
    }
    return remove_device(id, error);
}

bool emulation_session::set_port_device_type(device_instance_id parent_id, catalog_id port_id,
    catalog_id device_type_id, session_error &error) {
    error.clear();
    device_instance *parent = find_device(parent_id);
    if (!parent) return fail(error, SEK_missing_device, parent_id, 0, port_id.value, "port owner does not exist");
    const device_port_description *port = find_port(*parent, port_id);
    if (!port) return fail(error, SEK_missing_port, parent_id, 0, port_id.value, "device port does not exist");
    if (port->attach_phase != CAP_runtime)
        return fail(error, SEK_invalid_value, parent_id, 0, port_id.value, "device port cannot be changed at runtime");
    if (port->max_occupants != 1)
        return fail(error, SEK_invalid_value, parent_id, 0, port_id.value,
            "device replacement requires a single-occupant port");

    const device_relationship *current = nullptr;
    for (const device_relationship &relationship : live_relationships)
        if (relationship.relation != DR_contained && relationship.parent_id == parent_id &&
            relationship.port_id == port_id.value) {
            current = &relationship;
            break;
        }
    const device_instance_id old_id = current ? current->child_id : 0;
    const device_instance *old_device = old_id ? find_device(old_id) : nullptr;
    if (old_device && device_type_id && old_device->type->id == device_type_id) return true;

    if (!device_type_id) {
        if (!current) return true;
        if (port->min_occupants)
            return fail(error, SEK_minimum_occupancy, parent_id, old_id, port_id.value,
                "device port cannot be left empty");
        if (!detach(parent_id, port_id, old_id, error)) return false;
        if (old_device && old_device->ownership == DO_independent) return remove_independent_subtree(old_id, error);
        return true;
    }

    const device_type_description *new_type = catalog.find_device_type(device_type_id);
    if (!new_type)
        return fail(error, SEK_unknown_device_type, 0, parent_id, device_type_id.value,
            "replacement device type does not exist");
    const device_endpoint_description *new_endpoint = catalog.find_compatible_endpoint(*port, *new_type);
    if (!new_endpoint)
        return fail(error, SEK_incompatible, parent_id, 0, device_type_id.value,
            "replacement device is incompatible with the port");

    device_instance *new_device = create_independent_device(*new_type, 0, error);
    if (!new_device) return false;
    const device_instance_id new_id = new_device->id;

    std::string old_endpoint_id;
    device_relation old_relation = DR_attached;
    if (current) {
        old_endpoint_id = current->endpoint_id;
        old_relation = current->relation;
        if (!detach(parent_id, port_id, old_id, error)) {
            session_error cleanup_error;
            remove_device(new_id, cleanup_error);
            return false;
        }
    }

    if (!attach(parent_id, port_id, new_id, new_endpoint->id, DR_attached, error)) {
        session_error cleanup_error;
        remove_device(new_id, cleanup_error);
        if (old_id) attach(parent_id, port_id, old_id, {old_endpoint_id}, old_relation, cleanup_error);
        return false;
    }

    if (old_device && old_device->ownership == DO_independent && !remove_independent_subtree(old_id, error))
        return false;
    return true;
}

bool emulation_session::capture_peripheral_profile(device_instance_id root_id, peripheral_profile &profile,
    session_error &error) const {
    error.clear();
    const device_instance *root = find_device(root_id);
    if (!root || !root->root)
        return fail(error, SEK_missing_device, root_id, 0, {}, "peripheral profile root does not exist");

    profile.entries.clear();
    std::vector<device_instance_id> visited;
    std::function<bool(device_instance_id, std::string_view)> capture;
    capture = [&](device_instance_id parent_id, std::string_view prefix) {
        const device_instance *parent = find_device(parent_id);
        if (!parent) return fail(error, SEK_missing_device, parent_id, 0, prefix, "profile device does not exist");
        if (std::find(visited.begin(), visited.end(), parent_id) != visited.end())
            return fail(error, SEK_invalid_topology, parent_id, 0, prefix, "peripheral profile contains a cycle");
        visited.push_back(parent_id);

        for (const device_port_description &port : parent->type->ports) {
            if (port.attach_phase != CAP_runtime) continue;
            std::string path = prefix.empty() ? std::string(port.id.value)
                                              : std::string(prefix) + "/" + std::string(port.id.value);
            const device_relationship *attached = nullptr;
            for (const device_relationship &relationship : live_relationships)
                if (relationship.relation != DR_contained && relationship.parent_id == parent_id &&
                    relationship.port_id == port.id.value) {
                    attached = &relationship;
                    break;
                }
            const device_instance *child = attached ? find_device(attached->child_id) : nullptr;
            profile.entries.push_back({
                .port_path = path,
                .device_type_id = child ? std::string(child->type->id.value) : std::string{},
            });
            if (child && !capture(child->id, path)) return false;
        }
        visited.pop_back();
        return true;
    };
    return capture(root_id, {});
}

bool emulation_session::apply_peripheral_profile(device_instance_id root_id, const peripheral_profile &profile,
    session_error &error) {
    error.clear();
    const device_instance *root = find_device(root_id);
    if (!root || !root->root)
        return fail(error, SEK_missing_device, root_id, 0, {}, "peripheral profile root does not exist");

    std::vector<const peripheral_profile_entry *> ordered;
    ordered.reserve(profile.entries.size());
    for (const peripheral_profile_entry &entry : profile.entries) {
        if (entry.port_path.empty())
            return fail(error, SEK_invalid_value, root_id, 0, {}, "peripheral profile port path is empty");
        ordered.push_back(&entry);
    }
    std::sort(ordered.begin(), ordered.end(),
        [](const peripheral_profile_entry *left, const peripheral_profile_entry *right) {
            const size_t left_depth = std::count(left->port_path.begin(), left->port_path.end(), '/');
            const size_t right_depth = std::count(right->port_path.begin(), right->port_path.end(), '/');
            if (left_depth != right_depth) return left_depth < right_depth;
            return left->port_path < right->port_path;
        });
    for (size_t index = 1; index < ordered.size(); index++)
        if (ordered[index - 1]->port_path == ordered[index]->port_path)
            return fail(error, SEK_invalid_value, root_id, 0, ordered[index]->port_path,
                "peripheral profile port path is duplicated");

    for (const peripheral_profile_entry *entry : ordered) {
        device_instance_id parent_id = root_id;
        size_t begin = 0;
        while (true) {
            const size_t slash = entry->port_path.find('/', begin);
            const std::string_view port_id{
                entry->port_path.data() + begin,
                (slash == std::string::npos ? entry->port_path.size() : slash) - begin,
            };
            if (port_id.empty())
                return fail(error, SEK_invalid_value, parent_id, 0, entry->port_path,
                    "peripheral profile port path is invalid");
            if (slash == std::string::npos) {
                if (!set_port_device_type(parent_id, {port_id}, {entry->device_type_id}, error)) return false;
                break;
            }

            const device_relationship *relationship = nullptr;
            for (const device_relationship &candidate : live_relationships)
                if (candidate.relation != DR_contained && candidate.parent_id == parent_id &&
                    candidate.port_id == port_id) {
                    relationship = &candidate;
                    break;
                }
            if (!relationship)
                return fail(error, SEK_missing_relationship, parent_id, 0, entry->port_path,
                    "peripheral profile parent path is empty");
            parent_id = relationship->child_id;
            begin = slash + 1;
        }
    }
    return validate(error);
}

bool emulation_session::remove_independent_devices(session_error &error) {
    error.clear();

    while (true) {
        bool removed = false;
        for (auto relationship = live_relationships.rbegin(); relationship != live_relationships.rend();
            ++relationship) {
            const device_instance *parent = find_device(relationship->parent_id);
            const device_instance *child = find_device(relationship->child_id);
            const bool involves_independent = (parent && parent->ownership == DO_independent) ||
                (child && child->ownership == DO_independent);
            if (!involves_independent) continue;
            const device_relation relation = relationship->relation;
            const device_instance_id parent_id = relationship->parent_id;
            const device_instance_id child_id = relationship->child_id;
            const std::string port_id = relationship->port_id;
            if (relation == DR_contained) {
                if (!uncontain(parent_id, child_id, error)) return false;
            } else if (!detach(parent_id, {port_id}, child_id, error)) {
                return false;
            }
            removed = true;
            break;
        }
        if (!removed) break;
    }

    while (true) {
        device_instance_id remove_id = 0;
        for (auto device = owned_devices.rbegin(); device != owned_devices.rend(); ++device)
            if ((*device)->ownership == DO_independent) {
                remove_id = (*device)->id;
                break;
            }
        if (!remove_id) break;
        if (!remove_device(remove_id, error)) return false;
    }

    next_device_id = 1;
    for (const std::unique_ptr<device_instance> &device : owned_devices)
        next_device_id = std::max(next_device_id, device->id + 1);
    return true;
}

std::vector<device_instance *> emulation_session::devices()
{
    std::vector<device_instance *> result;
    result.reserve(owned_devices.size());
    for (const std::unique_ptr<device_instance> &device : owned_devices)
        result.push_back(device.get());
    return result;
}

std::vector<const device_instance *> emulation_session::devices() const
{
    std::vector<const device_instance *> result;
    result.reserve(owned_devices.size());
    for (const std::unique_ptr<device_instance> &device : owned_devices)
        result.push_back(device.get());
    return result;
}

std::vector<const device_instance *> emulation_session::roots() const
{
    std::vector<const device_instance *> result;
    for (const std::unique_ptr<device_instance> &device : owned_devices)
        if (device->root) result.push_back(device.get());
    return result;
}

std::vector<u32> emulation_session::port_position(device_instance_id id) const
{
    std::vector<u32> position;
    for (size_t depth = 0; id && depth <= owned_devices.size(); ++depth) {
        const device_relationship *up = nullptr;
        for (const device_relationship &relationship : live_relationships)
            if (relationship.child_id == id) {
                up = &relationship;
                break;
            }
        if (up) {
            if (up->relation != DR_contained) {
                const device_instance *parent = find_device(up->parent_id);
                u32 ordinal = 0;
                if (parent && parent->type)
                    for (const device_port_description &port : parent->type->ports) {
                        if (port.id.value == up->port_id) break;
                        ++ordinal;
                    }
                position.push_back(ordinal);
            }
            id = up->parent_id;
            continue;
        }
        const device_instance *device = find_device(id);
        id = device && device->ownership != DO_root && device->ownership != DO_independent ? device->owner_id : 0;
    }
    std::reverse(position.begin(), position.end());
    return position;
}

std::vector<device_instance *> emulation_session::devices_in_port_order() const
{
    std::vector<std::pair<std::vector<u32>, device_instance *>> placed;
    placed.reserve(owned_devices.size());
    for (const std::unique_ptr<device_instance> &device : owned_devices)
        placed.emplace_back(port_position(device->id), device.get());
    std::stable_sort(placed.begin(), placed.end(),
        [](const auto &left, const auto &right) { return left.first < right.first; });
    std::vector<device_instance *> result;
    result.reserve(placed.size());
    for (auto &[position, device] : placed) result.push_back(device);
    return result;
}

std::vector<const device_interface_instance *> emulation_session::interfaces(IO_CLASSES kind) const
{
    std::vector<const device_interface_instance *> result;
    for (const device_instance *device : devices_in_port_order()) {
        for (const device_interface_instance &interface : device->interfaces) {
            if (kind == HID_NONE || interface.kind == kind) result.push_back(&interface);
        }
    }
    return result;
}

std::vector<physical_io_device *> emulation_session::physical_io_devices(IO_CLASSES kind)
{
    std::vector<physical_io_device *> result;
    for (device_instance *device : devices_in_port_order())
        for (device_interface_instance &interface : device->interfaces)
            if (kind == HID_NONE || interface.kind == kind)
                result.push_back(static_cast<physical_io_device *>(interface.object));
    return result;
}

std::vector<const physical_io_device *> emulation_session::physical_io_devices(IO_CLASSES kind) const
{
    std::vector<const physical_io_device *> result;
    for (const device_instance *device : devices_in_port_order())
        for (const device_interface_instance &interface : device->interfaces)
            if (kind == HID_NONE || interface.kind == kind)
                result.push_back(static_cast<const physical_io_device *>(interface.object));
    return result;
}

device_control_instance emulation_session::find_control(IO_CLASSES interface_kind, catalog_id semantic_id) const {
    if (!semantic_id) return {};
    for (const device_interface_instance *interface : interfaces(interface_kind)) {
        if (!interface->description) continue;
        for (const hid_control_description &control : interface->description->controls)
            if (control.semantic_id == semantic_id)
                return {
                    .interface = interface,
                    .control = &control,
                };
    }
    return {};
}

std::span<const device_relationship> emulation_session::relationships() const
{
    return live_relationships;
}

void emulation_session::save_device_states(serialized_state &state) const
{
    for (const std::unique_ptr<device_instance> &device : owned_devices) {
        if (!device->type->state) continue;
        state.new_section("device", device_state_section_kind, static_cast<i32>(device->type->state.version));
        Sadd(state, &device->id, sizeof(device->id));
        device->type->state.serialize(device->object, state);
    }
}

bool emulation_session::load_device_states(serialized_state &state, session_error &error)
{
    error.clear();
    std::vector<device_instance_id> serialized_devices;
    for (serialized_state_section &section : state.sections) {
        if (section.kind != device_state_section_kind) continue;
        if (section.sz < sizeof(device_instance_id) ||
            section.offset + section.sz > state.buf.size())
            return fail(error, SEK_invalid_state, 0, 0, {}, "device state section is truncated");

        device_instance_id id = 0;
        memcpy(&id, state.buf.data() + section.offset, sizeof(id));
        device_instance *device = find_device(id);
        if (!device || !device->type->state)
            return fail(error, SEK_invalid_state, id, 0, {}, "device state has no matching live device");
        if (std::find(serialized_devices.begin(), serialized_devices.end(), id) != serialized_devices.end())
            return fail(error, SEK_invalid_state, id, 0, device->type->id.value,
                "device state is duplicated");
        serialized_devices.push_back(id);
    }

    for (const std::unique_ptr<device_instance> &device : owned_devices) {
        if (!device->type->state) continue;
        serialized_state_section *match = nullptr;
        for (serialized_state_section &section : state.sections) {
            if (section.kind != device_state_section_kind || section.sz < sizeof(device_instance_id)) continue;
            device_instance_id id = 0;
            memcpy(&id, state.buf.data() + section.offset, sizeof(id));
            if (id == device->id) {
                match = &section;
                break;
            }
        }
        if (!match)
            return fail(error, SEK_invalid_state, device->id, 0, device->type->id.value,
                "device state is missing");
        if (match->version != device->type->state.version)
            return fail(error, SEK_invalid_state, device->id, 0, device->type->id.value,
                "device state version does not match");

        state.cur_section = match;
        state.iter.offset = match->offset + sizeof(device_instance_id);
        if (!device->type->state.deserialize(device->object, state, match->version) ||
            state.iter.offset != match->offset + match->sz)
            return fail(error, SEK_invalid_state, device->id, 0, device->type->id.value,
                "device state payload is invalid");
    }
    return true;
}

bool emulation_session::validate(session_error &error) const
{
    error.clear();
    for (size_t i = 0; i < owned_devices.size(); i++) {
        const device_instance &device = *owned_devices[i];
        if (!device.id || !device.type || !device.object || device.path != device_path(device.id))
            return fail(error, SEK_invalid_topology, device.id, 0, {}, "device instance is invalid");
        if (catalog.find_device_type(device.type->id) != device.type)
            return fail(error, SEK_unknown_device_type, device.id, 0, device.type->id.value,
                        "device type is not registered in this catalog");
        for (size_t j = 0; j < i; j++) {
            if (owned_devices[j]->id == device.id)
                return fail(error, SEK_invalid_topology, device.id, 0, {},
                            "device instance ID is duplicated");
        }
        if (device.root && (device.owner_id || device.ownership != DO_root))
            return fail(error, SEK_invalid_owner, device.id, device.owner_id, {},
                        "root device ownership is invalid");
        if (!device.root && device.ownership == DO_root)
            return fail(error, SEK_invalid_owner, device.id, device.owner_id, {},
                        "non-root device has root ownership");
        if (!device.root && device.ownership == DO_independent && device.owner_id)
            return fail(error, SEK_invalid_owner, device.id, device.owner_id, {},
                        "independent device has an owner");
        if (!device.root && device.ownership != DO_independent
            && !find_device(device.owner_id))
            return fail(error, SEK_invalid_owner, device.id, device.owner_id, {},
                        "owned device has no owner");
        for (size_t interface_index = 0; interface_index < device.interfaces.size();
             interface_index++) {
            const device_interface_instance &interface = device.interfaces[interface_index];
            if (interface.owner_id != device.id || !catalog_id_valid({interface.id})
                || interface.kind <= HID_NONE || interface.kind > HID_VOICE
                || !interface.resolved_object()
                || interface.path != interface_path(device.id, interface.id))
                return fail(error, SEK_invalid_topology, device.id, 0, interface.id,
                            "device interface is invalid");
            for (size_t other = 0; other < interface_index; other++) {
                if (device.interfaces[other].id == interface.id)
                    return fail(error, SEK_duplicate_interface, device.id, 0, interface.id,
                                "device interface ID is duplicated");
            }
        }
    }

    for (size_t i = 0; i < live_relationships.size(); i++) {
        const device_relationship &relationship = live_relationships[i];
        const device_instance *parent = find_device(relationship.parent_id);
        const device_instance *child = find_device(relationship.child_id);
        if (!parent || !child || parent == child)
            return fail(error, SEK_invalid_topology, relationship.parent_id,
                        relationship.child_id, relationship.path,
                        "device relationship has invalid participants");
        if (relationship.relation == DR_contained) {
            if (!relationship.port_id.empty() || !relationship.endpoint_id.empty()
                || relationship.path != containment_path(parent->id, child->id)
                || containment_reaches(child->id, parent->id))
                return fail(error, SEK_invalid_topology, parent->id, child->id,
                            relationship.path, "containment relationship is invalid");
            continue;
        }
        if (relationship.relation != DR_attached && relationship.relation != DR_inserted)
            return fail(error, SEK_invalid_topology, parent->id, child->id, relationship.path,
                        "device relationship kind is invalid");
        const device_port_description *port = find_port(*parent, {relationship.port_id});
        const device_endpoint_description *endpoint = find_endpoint(*child,
                                                                    {relationship.endpoint_id});
        if (!port || !endpoint || relationship.port_description != port
            || relationship.endpoint_description != endpoint
            || !catalog.attachment_compatible(*port, *child->type, *endpoint)
            || !relationship.port_binding || !relationship.endpoint_binding
            || relationship.path != attachment_path(parent->id, port->id.value, child->id))
            return fail(error, SEK_invalid_topology, parent->id, child->id, relationship.path,
                        "attachment relationship is invalid");
        if (port_occupancy(parent->id, port->id.value) > port->max_occupants)
            return fail(error, SEK_port_full, parent->id, child->id, port->id.value,
                        "device port exceeds maximum occupancy");
        for (size_t j = 0; j < i; j++) {
            const device_relationship &other = live_relationships[j];
            if (other.relation != DR_contained && other.child_id == child->id
                && other.endpoint_id == endpoint->id.value)
                return fail(error, SEK_endpoint_in_use, child->id, parent->id,
                            endpoint->id.value, "device endpoint is attached more than once");
        }
    }

    for (const std::unique_ptr<device_instance> &device : owned_devices) {
        for (const device_port_description &port : device->type->ports) {
            u32 occupancy = port_occupancy(device->id, port.id.value);
            if (occupancy < port.min_occupants)
                return fail(error, SEK_minimum_occupancy, device->id, 0, port.id.value,
                            "device port is below minimum occupancy");
        }
    }
    for (size_t index = 0; index < live_resource_bindings.size(); ++index) {
        const resource_binding_instance &binding = live_resource_bindings[index];
        const device_instance *owner = find_device(binding.owner_id);
        if (!catalog_id_valid({binding.slot_id}) || !catalog_id_valid({binding.resource_id}) ||
            binding.backing_path.empty() || !owner || !catalog.find_resource(owner->type->id, {binding.resource_id}))
            return fail(error, SEK_invalid_topology, binding.owner_id, 0, binding.slot_id,
                "resource binding is invalid");
        for (size_t prior = 0; prior < index; ++prior)
            if (live_resource_bindings[prior].slot_id == binding.slot_id)
                return fail(error, SEK_invalid_topology, binding.owner_id, 0, binding.slot_id,
                    "resource binding slot is duplicated");
    }
    return true;
}

void emulation_session::detach_all()
{
    for (auto relationship = live_relationships.rbegin();
         relationship != live_relationships.rend(); ++relationship) {
        if (relationship->relation == DR_contained || !relationship->port_binding) continue;
        relationship->port_binding.operations->detach(relationship->port_binding.object,
                                                      relationship->endpoint_binding);
    }
    live_relationships.clear();
}

void emulation_session::destroy_all()
{
    for (auto device = owned_devices.rbegin(); device != owned_devices.rend(); ++device) {
        release_device(**device);
    }
    owned_devices.clear();
}

void emulation_session::release_device(device_instance &device) {
    live_resource_bindings.erase(std::remove_if(live_resource_bindings.begin(), live_resource_bindings.end(),
                                     [&](const resource_binding_instance &binding) {
                                         return binding.owner_id == device.id;
                                     }),
        live_resource_bindings.end());
    if (!device.object) return;
    if (device.factory_created && device.type && device.type->factory)
        device.type->factory.release(device.factory_context, device.object);
    else if (device.destroy)
        device.destroy(device.object);
    device.object = nullptr;
}
