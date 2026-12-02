#pragma once

#include "helpers/hardware_catalog.h"

#define CT_CONTROL(control_id, control_label, control_semantic) \
    {.id = {control_id}, .label = control_label, .semantic_id = {control_semantic}}

#define CT_LATCHING_CONTROL(control_id, control_label, control_semantic) \
    {.id = {control_id}, .label = control_label, .kind = HCK_latching_switch, .semantic_id = {control_semantic}}

#define CT_CONT_UP CT_CONTROL("up", "Up", "controller.up")
#define CT_CONT_DOWN CT_CONTROL("down", "Down", "controller.down")
#define CT_CONT_LEFT CT_CONTROL("left", "Left", "controller.left")
#define CT_CONT_RIGHT CT_CONTROL("right", "Right", "controller.right")
#define CT_CONT_DPAD CT_CONT_UP, CT_CONT_DOWN, CT_CONT_LEFT, CT_CONT_RIGHT
#define CT_CONT_FIRE1(control_id, control_label) CT_CONTROL(control_id, control_label, "controller.fire1")
#define CT_CONT_FIRE2(control_id, control_label) CT_CONTROL(control_id, control_label, "controller.fire2")
#define CT_CONT_FIRE3(control_id, control_label) CT_CONTROL(control_id, control_label, "controller.fire3")
#define CT_CONT_FIRE4(control_id, control_label) CT_CONTROL(control_id, control_label, "controller.fire4")
#define CT_CONT_FIRE5(control_id, control_label) CT_CONTROL(control_id, control_label, "controller.fire5")
#define CT_CONT_FIRE6(control_id, control_label) CT_CONTROL(control_id, control_label, "controller.fire6")
#define CT_BUTTON_A(control_semantic) CT_CONTROL("a", "A", control_semantic)
#define CT_BUTTON_B(control_semantic) CT_CONTROL("b", "B", control_semantic)
#define CT_BUTTON_C(control_semantic) CT_CONTROL("c", "C", control_semantic)
#define CT_BUTTON_D(control_semantic) CT_CONTROL("d", "D", control_semantic)
#define CT_BUTTON_X(control_semantic) CT_CONTROL("x", "X", control_semantic)
#define CT_BUTTON_Y(control_semantic) CT_CONTROL("y", "Y", control_semantic)
#define CT_BUTTON_ONE(control_semantic) CT_CONTROL("one", "1", control_semantic)
#define CT_BUTTON_TWO(control_semantic) CT_CONTROL("two", "2", control_semantic)
#define CT_BUTTON_I(control_semantic) CT_CONTROL("i", "I", control_semantic)
#define CT_BUTTON_II(control_semantic) CT_CONTROL("ii", "II", control_semantic)
#define CT_BUTTON_TRIANGLE(control_semantic) CT_CONTROL("triangle", "Triangle", control_semantic)
#define CT_BUTTON_CIRCLE(control_semantic) CT_CONTROL("circle", "Circle", control_semantic)
#define CT_BUTTON_CROSS(control_semantic) CT_CONTROL("cross", "Cross", control_semantic)
#define CT_BUTTON_SQUARE(control_semantic) CT_CONTROL("square", "Square", control_semantic)
#define CT_TWOBUTTONS(first_button, second_button) \
    CT_BUTTON_##first_button("controller.fire1"), CT_BUTTON_##second_button("controller.fire2")
#define CT_THREEBUTTONS(first_button, second_button, third_button) \
    CT_TWOBUTTONS(first_button, second_button), CT_BUTTON_##third_button("controller.fire3")
#define CT_FOURBUTTONS(first_button, second_button, third_button, fourth_button) \
    CT_TWOBUTTONS(first_button, second_button), \
    CT_BUTTON_##third_button("controller.fire3"), CT_BUTTON_##fourth_button("controller.fire4")
#define CT_FACE_DIAMOND(north_button, east_button, south_button, west_button) \
    CT_BUTTON_##north_button("controller.face_north"), CT_BUTTON_##east_button("controller.face_east"), \
    CT_BUTTON_##south_button("controller.face_south"), CT_BUTTON_##west_button("controller.face_west")
#define CT_CONT_START(control_id, control_label) CT_CONTROL(control_id, control_label, "controller.start")
#define CT_CONT_SELECT(control_id, control_label) CT_CONTROL(control_id, control_label, "controller.select")
#define CT_STARTSEL CT_CONT_START("start", "Start"), CT_CONT_SELECT("select", "Select")
#define CT_START_ONLY CT_CONT_START("start", "Start")
#define CT_CONT_LEFT_SHOULDER(control_id, control_label) \
    CT_CONTROL(control_id, control_label, "controller.shoulder_left")
#define CT_CONT_RIGHT_SHOULDER(control_id, control_label) \
    CT_CONTROL(control_id, control_label, "controller.shoulder_right")
#define CT_SHOULDERS \
    CT_CONT_LEFT_SHOULDER("l", "L"), CT_CONT_RIGHT_SHOULDER("r", "R")
#define CT_CONT_LEFT_SHOULDER2(control_id, control_label) \
    CT_CONTROL(control_id, control_label, "controller.shoulder_left2")
#define CT_CONT_RIGHT_SHOULDER2(control_id, control_label) \
    CT_CONTROL(control_id, control_label, "controller.shoulder_right2")

#define CT_CHASSIS_POWER CT_LATCHING_CONTROL("power", "Power", "chassis.power")
#define CT_CHASSIS_RESET CT_CONTROL("reset", "Reset", "chassis.reset")
#define CT_CHASSIS_PAUSE CT_CONTROL("pause", "Pause", "chassis.pause")

#define CT_KEY_KIND(control_id, control_label, common_key, control_kind) \
    {.id = {#control_id}, .label = control_label, .kind = control_kind, .key_id = common_key}
#define CT_KEY(control_id, control_label, common_key) \
    CT_KEY_KIND(control_id, control_label, common_key, HCK_momentary_button)
#define CT_TOGGLE_KEY(control_id, control_label, common_key) \
    CT_KEY_KIND(control_id, control_label, common_key, HCK_latching_switch)

#define CT_KEY_A CT_KEY(a, "A", JK_A)
#define CT_KEY_B CT_KEY(b, "B", JK_B)
#define CT_KEY_C CT_KEY(c, "C", JK_C)
#define CT_KEY_D CT_KEY(d, "D", JK_D)
#define CT_KEY_E CT_KEY(e, "E", JK_E)
#define CT_KEY_F CT_KEY(f, "F", JK_F)
#define CT_KEY_G CT_KEY(g, "G", JK_G)
#define CT_KEY_H CT_KEY(h, "H", JK_H)
#define CT_KEY_I CT_KEY(i, "I", JK_I)
#define CT_KEY_J CT_KEY(j, "J", JK_J)
#define CT_KEY_K CT_KEY(k, "K", JK_K)
#define CT_KEY_L CT_KEY(l, "L", JK_L)
#define CT_KEY_M CT_KEY(m, "M", JK_M)
#define CT_KEY_N CT_KEY(n, "N", JK_N)
#define CT_KEY_O CT_KEY(o, "O", JK_O)
#define CT_KEY_P CT_KEY(p, "P", JK_P)
#define CT_KEY_Q CT_KEY(q, "Q", JK_Q)
#define CT_KEY_R CT_KEY(r, "R", JK_R)
#define CT_KEY_S CT_KEY(s, "S", JK_S)
#define CT_KEY_T CT_KEY(t, "T", JK_T)
#define CT_KEY_U CT_KEY(u, "U", JK_U)
#define CT_KEY_V CT_KEY(v, "V", JK_V)
#define CT_KEY_W CT_KEY(w, "W", JK_W)
#define CT_KEY_X CT_KEY(x, "X", JK_X)
#define CT_KEY_Y CT_KEY(y, "Y", JK_Y)
#define CT_KEY_Z CT_KEY(z, "Z", JK_Z)

#define CT_KEYS_A_Z \
    CT_KEY_A, CT_KEY_B, CT_KEY_C, CT_KEY_D, CT_KEY_E, CT_KEY_F, CT_KEY_G, \
    CT_KEY_H, CT_KEY_I, CT_KEY_J, CT_KEY_K, CT_KEY_L, CT_KEY_M, CT_KEY_N, \
    CT_KEY_O, CT_KEY_P, CT_KEY_Q, CT_KEY_R, CT_KEY_S, CT_KEY_T, CT_KEY_U, \
    CT_KEY_V, CT_KEY_W, CT_KEY_X, CT_KEY_Y, CT_KEY_Z
#define CT_KEYS_Q_P \
    CT_KEY_Q, CT_KEY_W, CT_KEY_E, CT_KEY_R, CT_KEY_T, CT_KEY_Y, CT_KEY_U, CT_KEY_I, CT_KEY_O, CT_KEY_P
#define CT_KEYS_A_L \
    CT_KEY_A, CT_KEY_S, CT_KEY_D, CT_KEY_F, CT_KEY_G, CT_KEY_H, CT_KEY_J, CT_KEY_K, CT_KEY_L
#define CT_KEYS_Z_M \
    CT_KEY_Z, CT_KEY_X, CT_KEY_C, CT_KEY_V, CT_KEY_B, CT_KEY_N, CT_KEY_M

#define CT_KEY_0 CT_KEY(0, "0", JK_0)
#define CT_KEY_1 CT_KEY(1, "1", JK_1)
#define CT_KEY_2 CT_KEY(2, "2", JK_2)
#define CT_KEY_3 CT_KEY(3, "3", JK_3)
#define CT_KEY_4 CT_KEY(4, "4", JK_4)
#define CT_KEY_5 CT_KEY(5, "5", JK_5)
#define CT_KEY_6 CT_KEY(6, "6", JK_6)
#define CT_KEY_7 CT_KEY(7, "7", JK_7)
#define CT_KEY_8 CT_KEY(8, "8", JK_8)
#define CT_KEY_9 CT_KEY(9, "9", JK_9)
#define CT_KEYS_1_0 \
    CT_KEY_1, CT_KEY_2, CT_KEY_3, CT_KEY_4, CT_KEY_5, CT_KEY_6, CT_KEY_7, CT_KEY_8, CT_KEY_9, CT_KEY_0
#define CT_KEYS_0_9 \
    CT_KEY_0, CT_KEY_1, CT_KEY_2, CT_KEY_3, CT_KEY_4, CT_KEY_5, CT_KEY_6, CT_KEY_7, CT_KEY_8, CT_KEY_9
#define CT_KEYS_KEY_1_0 \
    CT_KEY(key_1, "1", JK_1), CT_KEY(key_2, "2", JK_2), CT_KEY(key_3, "3", JK_3), \
    CT_KEY(key_4, "4", JK_4), CT_KEY(key_5, "5", JK_5), CT_KEY(key_6, "6", JK_6), \
    CT_KEY(key_7, "7", JK_7), CT_KEY(key_8, "8", JK_8), CT_KEY(key_9, "9", JK_9), \
    CT_KEY(key_0, "0", JK_0)

#define CT_KEY_F1 CT_KEY(f1, "F1", JK_F1)
#define CT_KEY_F2 CT_KEY(f2, "F2", JK_F2)
#define CT_KEY_F3 CT_KEY(f3, "F3", JK_F3)
#define CT_KEY_F4 CT_KEY(f4, "F4", JK_F4)
#define CT_KEY_F5 CT_KEY(f5, "F5", JK_F5)
#define CT_KEY_F6 CT_KEY(f6, "F6", JK_F6)
#define CT_KEY_F7 CT_KEY(f7, "F7", JK_F7)
#define CT_KEYS_F1_F2 CT_KEY_F1, CT_KEY_F2
#define CT_KEYS_F1_F7 CT_KEY_F1, CT_KEY_F2, CT_KEY_F3, CT_KEY_F4, CT_KEY_F5, CT_KEY_F6, CT_KEY_F7
#define CT_KEY_F8 CT_KEY(f8, "F8", JK_F8)
#define CT_KEY_F9 CT_KEY(f9, "F9", JK_F9)
#define CT_KEY_F10 CT_KEY(f10, "F10", JK_F10)
#define CT_KEY_F11 CT_KEY(f11, "F11", JK_F11)
#define CT_KEY_F12 CT_KEY(f12, "F12", JK_F12)
#define CT_KEYS_F1_F12 CT_KEYS_F1_F7, CT_KEY_F8, CT_KEY_F9, CT_KEY_F10, CT_KEY_F11, CT_KEY_F12

#define CT_KEYS_ARROWS \
    CT_KEY(up, "Up", JK_UP), CT_KEY(down, "Down", JK_DOWN), \
    CT_KEY(left, "Left", JK_LEFT), CT_KEY(right, "Right", JK_RIGHT)
#define CT_KEYS_ARROW_KEYS \
    CT_KEY(arrow_left, "Left", JK_LEFT), CT_KEY(arrow_up, "Up", JK_UP), \
    CT_KEY(arrow_down, "Down", JK_DOWN), CT_KEY(arrow_right, "Right", JK_RIGHT)

#define CT_CONTROLS(variable_name, ...) \
    static constexpr hid_control_description variable_name[]{__VA_ARGS__}

#define CONTROLS(...) CT_CONTROLS(controls, __VA_ARGS__)

#define CT_LAYOUT(item_control_id, control_label, x_position, y_position) \
    {.control_id = {item_control_id}, .label = control_label, .x = x_position, .y = y_position}

#define CT_LAYOUT_SIZED(item_control_id, control_label, x_position, y_position, item_width, item_height) \
    {.control_id = {item_control_id}, .label = control_label, .x = x_position, .y = y_position, \
        .width = item_width, .height = item_height}

#define CT_KEY_LAYOUT(key_name, key_label, x_position, y_position) \
    {.control_id = {#key_name}, .label = #key_name, .shifted_label = key_label, \
        .caps_label = key_label, .x = x_position, .y = y_position}

#define CT_KEY_LAYOUT_SHIFTED(key_name, key_label, shifted_key_label, x_position, y_position) \
    {.control_id = {#key_name}, .label = key_label, .shifted_label = shifted_key_label, \
        .x = x_position, .y = y_position}

#define CT_KEY_LAYOUT_SHIFTED_SIZED(key_name, key_label, shifted_key_label, \
    x_position, y_position, item_width) \
    {.control_id = {#key_name}, .label = key_label, .shifted_label = shifted_key_label, \
        .x = x_position, .y = y_position, .width = item_width}

#define CT_KEY_LAYOUT_Q_T(x_position, y_position) \
    CT_KEY_LAYOUT(q, "Q", x_position, y_position), \
    CT_KEY_LAYOUT(w, "W", (x_position) + 1, y_position), \
    CT_KEY_LAYOUT(e, "E", (x_position) + 2, y_position), \
    CT_KEY_LAYOUT(r, "R", (x_position) + 3, y_position), \
    CT_KEY_LAYOUT(t, "T", (x_position) + 4, y_position)
#define CT_KEY_LAYOUT_Y_P(x_position, y_position) \
    CT_KEY_LAYOUT(y, "Y", x_position, y_position), \
    CT_KEY_LAYOUT(u, "U", (x_position) + 1, y_position), \
    CT_KEY_LAYOUT(i, "I", (x_position) + 2, y_position), \
    CT_KEY_LAYOUT(o, "O", (x_position) + 3, y_position), \
    CT_KEY_LAYOUT(p, "P", (x_position) + 4, y_position)
#define CT_KEY_LAYOUT_Q_P(x_position, y_position) \
    CT_KEY_LAYOUT_Q_T(x_position, y_position), CT_KEY_LAYOUT_Y_P((x_position) + 5, y_position)

#define CT_KEY_LAYOUT_A_G(x_position, y_position) \
    CT_KEY_LAYOUT(a, "A", x_position, y_position), \
    CT_KEY_LAYOUT(s, "S", (x_position) + 1, y_position), \
    CT_KEY_LAYOUT(d, "D", (x_position) + 2, y_position), \
    CT_KEY_LAYOUT(f, "F", (x_position) + 3, y_position), \
    CT_KEY_LAYOUT(g, "G", (x_position) + 4, y_position)
#define CT_KEY_LAYOUT_H_L(x_position, y_position) \
    CT_KEY_LAYOUT(h, "H", x_position, y_position), \
    CT_KEY_LAYOUT(j, "J", (x_position) + 1, y_position), \
    CT_KEY_LAYOUT(k, "K", (x_position) + 2, y_position), \
    CT_KEY_LAYOUT(l, "L", (x_position) + 3, y_position)
#define CT_KEY_LAYOUT_A_L(x_position, y_position) \
    CT_KEY_LAYOUT_A_G(x_position, y_position), CT_KEY_LAYOUT_H_L((x_position) + 5, y_position)

#define CT_KEY_LAYOUT_Z_V(x_position, y_position) \
    CT_KEY_LAYOUT(z, "Z", x_position, y_position), \
    CT_KEY_LAYOUT(x, "X", (x_position) + 1, y_position), \
    CT_KEY_LAYOUT(c, "C", (x_position) + 2, y_position), \
    CT_KEY_LAYOUT(v, "V", (x_position) + 3, y_position)
#define CT_KEY_LAYOUT_B_M(x_position, y_position) \
    CT_KEY_LAYOUT(b, "B", x_position, y_position), \
    CT_KEY_LAYOUT(n, "N", (x_position) + 1, y_position), \
    CT_KEY_LAYOUT(m, "M", (x_position) + 2, y_position)
#define CT_KEY_LAYOUT_Z_M(x_position, y_position) \
    CT_KEY_LAYOUT_Z_V(x_position, y_position), CT_KEY_LAYOUT_B_M((x_position) + 4, y_position)

#define CT_LAYOUT_UP(y_position) CT_LAYOUT("up", "^", 1, y_position)
#define CT_LAYOUT_DOWN(y_position) CT_LAYOUT("down", "v", 1, y_position)
#define CT_LAYOUT_LEFT(y_position) CT_LAYOUT("left", "<", 0, y_position)
#define CT_LAYOUT_RIGHT(y_position) CT_LAYOUT("right", ">", 2, y_position)

#define CT_LAYOUT_DESCRIPTION(variable_name, layout_label, layout_width, layout_height, ...) \
    static constexpr hid_layout_item_description variable_name##_items[]{__VA_ARGS__}; \
    static constexpr hid_layout_description variable_name{ \
        .label = layout_label, .width = layout_width, .height = layout_height, \
        .items = variable_name##_items, \
    }

#define LAYOUT(layout_label, layout_width, layout_height, ...) \
    CT_LAYOUT_DESCRIPTION(layout, layout_label, layout_width, layout_height, __VA_ARGS__)

#define CT_EXTENSIONS(variable_name, ...) \
    static constexpr std::string_view variable_name[]{__VA_ARGS__}

#define CT_FACTORY(create_function, release_function) \
    .factory = {.create = create_function, .release = release_function}

#define CT_POWER(power_on_function, power_off_function) \
    .power = {.power_on = power_on_function, .power_off = power_off_function}

#define CT_STATE(state_version, serialize_function, deserialize_function) \
    .state = {.version = state_version, .serialize = serialize_function, .deserialize = deserialize_function}

#define CT_CONFIGURATION(configuration_list) .configuration = configuration_list
#define CT_ENDPOINT_LIST(endpoint_list) .endpoints = endpoint_list
#define CT_PORT_LIST(port_list) .ports = port_list
#define CT_INTERFACE_LIST(interface_list) .interfaces = interface_list
#define CT_RESOURCE_LIST(resource_list) .resources = resource_list

#define CT_DEVICE_TYPE(variable_name, device_id, device_label, ...) \
    static constexpr device_type_description variable_name{ \
        .id = {device_id}, .label = device_label, __VA_ARGS__, \
    }

#define CT_SIMPLE_DEVICE(variable_name, device_id, device_label) \
    static constexpr device_type_description variable_name{ \
        .id = {device_id}, .label = device_label, \
    }

#define CT_DEVICE(variable_name, device_id, device_label, port_list, interface_list, resource_list) \
    CT_DEVICE_TYPE(variable_name, device_id, device_label, \
        CT_PORT_LIST(port_list), CT_INTERFACE_LIST(interface_list), CT_RESOURCE_LIST(resource_list))

#define DEVICE(device_id, device_label) CT_DEVICE(device, device_id, device_label, {}, interfaces, resources)
#define DEVICE_WITH_PORTS(device_id, device_label) CT_DEVICE(device, device_id, device_label, ports, interfaces, resources)

#define CT_ATTACHMENT_CONTRACT(variable_name, contract_id, contract_label) \
    static constexpr attachment_contract_description variable_name{ \
        .id = {contract_id}, .label = contract_label, \
    }

#define CT_ENDPOINT(endpoint_id, contract_value, endpoint_binder) \
    {.id = {endpoint_id}, .contract_id = {contract_value}, .bind = endpoint_binder}

#define CT_CAPABLE_ENDPOINT(endpoint_id, contract_value, endpoint_capabilities, endpoint_binder) \
    {.id = {endpoint_id}, .contract_id = {contract_value}, \
        .capabilities = endpoint_capabilities, .bind = endpoint_binder}

#define CT_ENDPOINTS(variable_name, ...) \
    static constexpr device_endpoint_description variable_name[]{__VA_ARGS__}

#define CT_PORT(port_id, port_label, contract_value, port_binder) \
    {.id = {port_id}, .label = port_label, .contract_id = {contract_value}, .bind = port_binder}

#define CT_CAPABLE_PORT(port_id, port_label, contract_value, port_capabilities, port_binder) \
    {.id = {port_id}, .label = port_label, .contract_id = {contract_value}, \
        .required_capabilities = port_capabilities, .bind = port_binder}

#define CT_CONSTRUCT_PORT(port_id, port_label, contract_value, port_binder) \
    {.id = {port_id}, .label = port_label, .contract_id = {contract_value}, \
        .attach_phase = CAP_construct, .bind = port_binder}

#define CT_REQUIRED_CONSTRUCT_PORT(port_id, port_label, contract_value, port_binder) \
    {.id = {port_id}, .label = port_label, .contract_id = {contract_value}, \
        .attach_phase = CAP_construct, .min_occupants = 1, .bind = port_binder}

#define CT_PORTS(variable_name, ...) \
    static constexpr device_port_description variable_name[]{__VA_ARGS__}

#define CT_LAUNCH_RESOURCE(reference_id, reference_label, device_type, resource_value) \
    {.id = {reference_id}, .label = reference_label, \
        .device_type_id = {device_type}, .resource_id = {resource_value}}

#define CT_OWNED_LAUNCH_RESOURCE(reference_id, reference_label, device_type, resource_value, owner_role) \
    {.id = {reference_id}, .label = reference_label, .device_type_id = {device_type}, \
        .resource_id = {resource_value}, .owner_role_id = {owner_role}}

#define CT_LAUNCH_RESOURCES(variable_name, ...) \
    static constexpr resource_reference_description variable_name[]{__VA_ARGS__}

#define CT_MEDIA_RESOURCE(resource_id, resource_label, extension_list) \
    {.id = {resource_id}, .label = resource_label, .kind = RK_media, \
        .bind_phase = CAP_runtime, .accepted_file_extensions = extension_list}

#define CT_FIRMWARE_RESOURCE(resource_id, resource_label) \
    {.id = {resource_id}, .label = resource_label, .kind = RK_firmware, .bind_phase = CAP_construct}

#define CT_BUFFERED_RESOURCE(resource_id, resource_label) \
    {.id = {resource_id}, .label = resource_label, .kind = RK_buffered_storage, \
        .bind_phase = CAP_power_on, .writable = true}

#define CT_RUNTIME_BUFFERED_RESOURCE(resource_id, resource_label, extension_list) \
    {.id = {resource_id}, .label = resource_label, .kind = RK_buffered_storage, \
        .bind_phase = CAP_runtime, .writable = true, .accepted_file_extensions = extension_list}

#define CT_BLOCK_RESOURCE(resource_id, resource_label, resource_phase, extension_list, blank_media_list) \
    {.id = {resource_id}, .label = resource_label, .kind = RK_block_storage, \
        .bind_phase = resource_phase, .writable = true, \
        .accepted_file_extensions = extension_list, .blank_media_profiles = blank_media_list}

#define CT_MAPPED_BLOCK_RESOURCE(resource_id, resource_label, resource_phase, extension_list, blank_media_list) \
    {.id = {resource_id}, .label = resource_label, .kind = RK_block_storage, \
        .bind_phase = resource_phase, .writable = true, .map_host_file = true, \
        .accepted_file_extensions = extension_list, .blank_media_profiles = blank_media_list}

#define CT_FRONTEND_DISK_RESOURCE(resource_id, resource_label, resource_phase, extension_list, blank_media_list) \
    {.id = {resource_id}, .label = resource_label, .kind = RK_block_storage, \
        .bind_phase = resource_phase, .writable = true, .map_host_file = true, .frontend_disk = true, \
        .accepted_file_extensions = extension_list, .blank_media_profiles = blank_media_list}

#define CT_RESOURCES(variable_name, ...) \
    static constexpr resource_description variable_name[]{__VA_ARGS__}

#define CT_BLANK_MEDIA(profile_id, profile_label, extension, byte_size, sector_byte_size) \
    {.id = {profile_id}, .label = profile_label, .file_extension = extension, \
        .size_bytes = byte_size, .sector_size = sector_byte_size}

#define CT_SPARSE_BLANK_MEDIA(profile_id, profile_label, extension, byte_size, sector_byte_size) \
    {.id = {profile_id}, .label = profile_label, .file_extension = extension, \
        .size_bytes = byte_size, .sector_size = sector_byte_size, .sparse = true}

#define CT_BLANK_MEDIA_PROFILES(variable_name, ...) \
    static constexpr blank_media_profile_description variable_name[]{__VA_ARGS__}

#define CT_INTERFACE(interface_id, interface_label, interface_kind, interface_binder) \
    {.id = {interface_id}, .label = interface_label, .kind = interface_kind, .bind = interface_binder}

#define CT_RESOURCE_INTERFACE(interface_id, interface_label, interface_kind, interface_binder, resource_value) \
    {.id = {interface_id}, .label = interface_label, .kind = interface_kind, \
        .bind = interface_binder, .resource_id = {resource_value}}

#define CT_HID_INTERFACE(interface_id, interface_label, interface_kind, interface_binder, control_list, control_layout) \
    {.id = {interface_id}, .label = interface_label, .kind = interface_kind, \
        .bind = interface_binder, .controls = control_list, .layout = &control_layout}

#define CT_CONTROL_INTERFACE(interface_id, interface_label, interface_kind, interface_binder, control_list) \
    {.id = {interface_id}, .label = interface_label, .kind = interface_kind, \
        .bind = interface_binder, .controls = control_list}

#define CT_INTERFACES(variable_name, ...) \
    static constexpr device_interface_description variable_name[]{__VA_ARGS__}

#define CT_FIRMWARE_FILE(file_name, file_hash, file_label) \
    {.filename = file_name, .sha256 = file_hash, .label = file_label}

#define CT_UNVERIFIED_FIRMWARE_FILE(file_name, file_label) \
    {.filename = file_name, .label = file_label}

#define CT_WRITABLE_FIRMWARE_FILE(file_name, file_label) \
    {.filename = file_name, .label = file_label, .writable = true}

#define CT_OPTIONAL_FIRMWARE_FILE(file_name, file_hash, file_label) \
    {.filename = file_name, .sha256 = file_hash, .label = file_label, .optional = true}

#define CT_WRITABLE_HASHED_FIRMWARE_FILE(file_name, file_hash, file_label) \
    {.filename = file_name, .sha256 = file_hash, .label = file_label, .writable = true}

#define CT_DEPENDENT_FIRMWARE_FILE(file_name, file_hash, file_label, dependency_list) \
    {.filename = file_name, .sha256 = file_hash, .label = file_label, .dependencies = dependency_list}

#define CT_FIRMWARE_FILES(variable_name, ...) \
    static constexpr firmware_file_description variable_name[]{__VA_ARGS__}

#define CT_FIRMWARE(variable_name, directory_name, firmware_file_list) \
    static constexpr firmware_description variable_name{ \
        .directory_id = directory_name, .files = firmware_file_list, \
    }

#define CT_UNKNOWN_FIRMWARE(variable_name, directory_name, firmware_file_list) \
    static constexpr firmware_description variable_name{ \
        .directory_id = directory_name, .allow_unknown = true, .files = firmware_file_list, \
    }

#define CT_SINGLE_FIRMWARE(variable_name, directory_name, file_name, file_hash, file_label) \
    CT_FIRMWARE_FILES(variable_name##_files, CT_FIRMWARE_FILE(file_name, file_hash, file_label)); \
    CT_FIRMWARE(variable_name, directory_name, variable_name##_files)

#define SINGLE_FIRMWARE(directory_name, file_name, file_hash, file_label) \
    CT_SINGLE_FIRMWARE(firmware, directory_name, file_name, file_hash, file_label)

#define CT_SINGLE_UNKNOWN_FIRMWARE(variable_name, directory_name, file_name, file_hash, file_label) \
    CT_FIRMWARE_FILES(variable_name##_files, CT_FIRMWARE_FILE(file_name, file_hash, file_label)); \
    CT_UNKNOWN_FIRMWARE(variable_name, directory_name, variable_name##_files)

#define CT_SINGLE_UNVERIFIED_FIRMWARE(variable_name, directory_name, file_name, file_label) \
    CT_FIRMWARE_FILES(variable_name##_files, CT_UNVERIFIED_FIRMWARE_FILE(file_name, file_label)); \
    CT_FIRMWARE(variable_name, directory_name, variable_name##_files)

#define CT_CHOICE(choice_id, choice_label, numeric_value) \
    {.id = {choice_id}, .label = choice_label, .value = numeric_value}

#define CT_CHOICE_IN_DEVELOPMENT(choice_id, choice_label, numeric_value) \
    {.id = {choice_id}, .label = choice_label, .value = numeric_value, .in_development = true}

#define CT_CHOICE_RETIRED(choice_id, choice_label, numeric_value) \
    {.id = {choice_id}, .label = choice_label, .value = numeric_value, .retired = true}

#define CT_CONFIG_DEPENDENCY(field, expected_text) \
    {.field_id = {field}, .text = expected_text}

#define CT_CONFIG_DEPENDENCIES(variable_name, ...) \
    static constexpr config_dependency_description variable_name[]{__VA_ARGS__}

#define CT_CHOICES(variable_name, ...) \
    static constexpr config_choice_description variable_name[]{__VA_ARGS__}

#define CT_DEFAULT(value) value

#define CT_CHOICE_FIELD(field_id, field_label, default_choice, choice_list) \
    {.id = {field_id}, .label = field_label, .kind = CVK_choice, \
        .default_choice_id = {default_choice}, .choices = choice_list}

#define CT_ADDED_CHOICE_FIELD(field_id, field_label, default_choice, historical_choice, choice_list)     {.id = {field_id}, .label = field_label, .kind = CVK_choice,         .default_choice_id = {default_choice}, .choices = choice_list,         .historical_choice_id = {historical_choice}}

#define CT_CONFIG_FIELDS(variable_name, ...) \
    static constexpr config_field_description variable_name[]{__VA_ARGS__}

#define CT_OPTION_CHOICES(variable_name, ...) CT_CHOICES(variable_name, __VA_ARGS__)

#define CT_CORE_OPTION_CHOICE(option_id, option_label, default_value, option_choices, ...) \
    {.id = {option_id}, .label = option_label, .kind = COK_choice, \
        .default_integer = default_value, .choices = option_choices, __VA_ARGS__}

#define CT_CORE_OPTION_BOOL(option_id, option_label, default_value, ...) \
    {.id = {option_id}, .label = option_label, .kind = COK_boolean, \
        .default_integer = default_value, __VA_ARGS__}

#define CT_CORE_OPTION_INTEGER(option_id, option_label, default_value, min_value, max_value, ...) \
    {.id = {option_id}, .label = option_label, .kind = COK_integer, \
        .default_integer = default_value, .has_integer_range = true, \
        .minimum_integer = min_value, .maximum_integer = max_value, __VA_ARGS__}

#define CT_CORE_OPTION_ACTION(option_id, option_label, ...) \
    {.id = {option_id}, .label = option_label, .kind = COK_action, \
        .persistent = false, .record = false, __VA_ARGS__}

#define CT_FRONTEND_OPTION_CHOICE(option_id, option_label, default_value, option_choices, ...) \
    {.id = {option_id}, .label = option_label, .kind = COK_choice, \
        .default_integer = default_value, .choices = option_choices, .consumer = COC_frontend, __VA_ARGS__}

#define CT_FRONTEND_OPTION_BOOL(option_id, option_label, default_value, ...) \
    {.id = {option_id}, .label = option_label, .kind = COK_boolean, \
        .default_integer = default_value, .consumer = COC_frontend, __VA_ARGS__}

#define CT_OPTION_POWER_ON .apply_phase = CAP_power_on
#define CT_OPTION_VOLATILE .persistent = false
#define CT_OPTION_NOT_RECORDED .record = false
#define CT_OPTION_CATEGORY(value) .category = value
#define CT_OPTION_HELP(value) .help = value
#define CT_OPTION_REQUIRES(value) .required_capability_id = {value}
#define CT_OPTION_LEGACY_VALUE(value) .has_legacy_value = true, .legacy_integer = value

#define CT_OPTIONS(variable_name, ...) \
    static constexpr core_option_description variable_name[]{__VA_ARGS__}

#define CT_CHD_MODE_CHOICES(variable_name) \
    CT_OPTION_CHOICES(variable_name, \
        CT_CHOICE("async", "Async (background to RAM)", 0), \
        CT_CHOICE("stream", "Stream (minimal RAM)", 3), \
        CT_CHOICE("disc", "Decompress to disc", 1), \
        CT_CHOICE("ram", "Decompress to RAM (up front)", 2))

#define CT_CHD_MODE_OPTION(choice_list) \
    CT_FRONTEND_OPTION_CHOICE("chd_mode", "CHD Disc Loading", 0, choice_list, \
        CT_OPTION_POWER_ON, CT_OPTION_CATEGORY("Storage"))

#define CT_M68K_SPEED_CHOICES(variable_name) \
    CT_OPTION_CHOICES(variable_name, \
        CT_CHOICE("accurate", "Slow (accurate)", 0), \
        CT_CHOICE("fast", "Fast (inaccurate)", 1))

#define CT_M68K_SPEED_OPTION(choice_list) \
    CT_CORE_OPTION_CHOICE("m68k_speed", "M68000 CPU", 0, choice_list, CT_OPTION_CATEGORY("CPU"))

#define CT_PERIPHERAL(port, device_type) \
    {.port_path = port, .device_type_id = {device_type}}

#define CT_PERIPHERALS(variable_name, ...) \
    static constexpr peripheral_profile_entry_description variable_name[]{__VA_ARGS__}

#define CT_PERIPHERAL_PROFILE(variable_name, peripheral_list) \
    static constexpr peripheral_profile_description variable_name{.entries = peripheral_list}

#define CT_FAMILY(variable_name, family_id, family_label, family_maker, mode_list) \
    static constexpr core_family_description variable_name{ \
        .id = {family_id}, .label = family_label, .maker = family_maker, .modes = mode_list, \
    }

#define FAMILY(family_id, family_label, family_maker) CT_FAMILY(family, family_id, family_label, family_maker, modes)

#define CT_COMPUTER_FAMILY(variable_name, family_id, family_label, family_maker, mode_list) \
    static constexpr core_family_description variable_name{ \
        .id = {family_id}, .label = family_label, .maker = family_maker, .modes = mode_list, .computer = true, \
    }

#define COMPUTER_FAMILY(family_id, family_label, family_maker) \
    CT_COMPUTER_FAMILY(family, family_id, family_label, family_maker, modes)

#define CT_MODE_CONFIGURATION(configuration_list) .configuration = configuration_list
#define CT_MODE_OPTIONS(option_list) .options = option_list
#define CT_MODE_FIRMWARE(firmware_description) .firmware = &firmware_description
#define CT_MODE_LAUNCH_RESOURCES(resource_list) .launch_resources = resource_list
#define CT_MODE_DEFAULT_RESOURCE(resource_id) .default_launch_resource_id = {resource_id}
#define CT_MODE_AUTO_EXTENSIONS(extension_list) .auto_detect_file_extensions = extension_list
#define CT_MODE_DEFAULT_PERIPHERALS(profile) .default_peripheral_profile = &profile
#define CT_MODE_MOVED_CHOICES(choice_list) .moved_choices = choice_list
#define CT_MOVED_CHOICES(variable_name, ...) \
    static constexpr moved_choice_description variable_name[]{__VA_ARGS__}
#define CT_MOVED_CHOICE(field, choice, mode) {.field_id = {field}, .choice_id = {choice}, .mode_id = {mode}}
#define CT_MODE_IN_DEVELOPMENT .in_development = true
#define CT_MODE_UNAVAILABLE .unavailable = true
#define CT_MODE_OVERSCAN .overscan = true

#define CT_CORE_MODE(mode_id, mode_label, system_id, root_device_id, ...) \
    {.id = {mode_id}, .label = mode_label, .system = system_id, \
        .root_device_type_id = {root_device_id}, __VA_ARGS__}

#define CT_MODES(variable_name, ...) \
    static constexpr core_mode_description variable_name[]{__VA_ARGS__}

#define MODES(...) CT_MODES(modes, __VA_ARGS__)

namespace catalog_declaration
{

inline bool register_entry(hardware_catalog &catalog, catalog_error &error,
    const attachment_contract_description &description) {
    return catalog.register_attachment_contract(description, error);
}

inline bool register_entry(hardware_catalog &catalog, catalog_error &error,
    const device_type_description &description) {
    return catalog.register_device_type(description, error);
}

template<typename... Entries>
bool register_hardware(hardware_catalog &catalog, catalog_error &error,
    const core_family_description &family, const Entries &...entries) {
    return (register_entry(catalog, error, entries) && ...)
        && catalog.register_core_family(family, error);
}

}

#define REGISTER_HARDWARE(system_name, family_description, ...) \
    bool register_##system_name##_hardware(hardware_catalog &cat, catalog_error &err) { \
        return catalog_declaration::register_hardware(cat, err, family_description, __VA_ARGS__); \
    }

namespace catalog_hid
{

inline constexpr hid_control_description power_reset_controls[]{
    CT_CHASSIS_POWER,
    CT_CHASSIS_RESET,
};

inline constexpr hid_control_description power_controls[]{
    CT_CHASSIS_POWER,
};

}

#define CT_BIND(core_type, member) \
    [](void *device) -> void * { return &static_cast<core_type *>(device)->member; }

#define CATALOG_PIO_BIND(member) CT_BIND(CATALOG_CORE, member)

#define CATALOG_PIO_CONTROLS(member, interface_label, control_descriptions, control_layout) \
    {.id = {"controls"}, .label = interface_label, .kind = HID_CONTROLLER, \
        .bind = CATALOG_PIO_BIND(member), .controls = control_descriptions, .layout = &control_layout}

#define CATALOG_PIO_CHASSIS(interface_label, control_descriptions) \
    {.id = {"chassis"}, .label = interface_label, .kind = HID_CHASSIS, \
        .bind = CATALOG_PIO_BIND(pios.chassis), .controls = control_descriptions}

#define CATALOG_PIO_POWER_CHASSIS(interface_label) \
    CATALOG_PIO_CHASSIS(interface_label, catalog_hid::power_controls)

#define CATALOG_PIO_CARTRIDGE \
    {.id = {"cartridge_slot"}, .label = "Cartridge slot", .kind = HID_CART_PORT, \
        .bind = CATALOG_PIO_BIND(pios.cartridge), .resource_id = {"cartridge"}}

#define CATALOG_PIO_DISPLAY(interface_label) \
    {.id = {"display"}, .label = interface_label, .kind = HID_DISPLAY, \
        .bind = CATALOG_PIO_BIND(pios.display)}

#define CATALOG_PIO_LCD CATALOG_PIO_DISPLAY("LCD")
#define CATALOG_PIO_VIDEO_OUTPUT CATALOG_PIO_DISPLAY("Video output")

#define CATALOG_PIO_AUDIO_CHANNEL(member, interface_id, interface_label) \
    {.id = {interface_id}, .label = interface_label, .kind = HID_AUDIO_CHANNEL, \
        .bind = CATALOG_PIO_BIND(member)}

#define CATALOG_PIO_AUDIO CATALOG_PIO_AUDIO_CHANNEL(pios.audio, "audio", "Audio")

#define CATALOG_PIO_RTC(interface_id, interface_label) \
    {.id = {interface_id}, .label = interface_label, .kind = HID_RTC, \
        .bind = CATALOG_PIO_BIND(pios.rtc)}

#define CATALOG_PIO_NVRAM(member, interface_id, interface_label, resource) \
    {.id = {interface_id}, .label = interface_label, .kind = HID_NVRAM, \
        .bind = CATALOG_PIO_BIND(member), .resource_id = {resource}}
