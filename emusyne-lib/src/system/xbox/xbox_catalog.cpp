#include "helpers/catalog_hid_common.h"
#include "xbox_bus.h"
#include "xbox_catalog.h"
namespace {
CT_ATTACHMENT_CONTRACT(controller_contract, "xbox.controller_port", "Xbox controller port");
CT_ATTACHMENT_CONTRACT(expansion_contract, "xbox.expansion_slot", "Xbox controller expansion slot");
CT_ENDPOINTS(controller_endpoints, CT_ENDPOINT("usb", "xbox.controller_port", XBOX::USB::DEVICE::bind_controller_endpoint));
CT_CONTROLS(controller_controls,
    CT_CONT_DPAD, CT_FACE_DIAMOND(Y, B, A, X),
    CT_CONTROL("white", "White", "controller.fire5"),
    CT_CONTROL("black", "Black", "controller.fire6"),
    CT_START_ONLY, CT_CONT_SELECT("back", "Back"),
    CT_CONTROL("left_stick", "Left stick", "controller.stick_left_click"),
    CT_CONTROL("right_stick", "Right stick", "controller.stick_right_click"),
    {.id = {"left_stick_x"}, .label = "Left stick X", .kind = HCK_analog_axis, .semantic_id = {"controller.stick_x"}},
    {.id = {"left_stick_y"}, .label = "Left stick Y", .kind = HCK_analog_axis, .semantic_id = {"controller.stick_y"}},
    {.id = {"right_stick_x"}, .label = "Right stick X", .kind = HCK_analog_axis, .semantic_id = {"controller.right_stick_x"}},
    {.id = {"right_stick_y"}, .label = "Right stick Y", .kind = HCK_analog_axis, .semantic_id = {"controller.right_stick_y"}},
    {.id = {"left_trigger"}, .label = "Left trigger", .kind = HCK_analog_axis, .semantic_id = {"controller.shoulder_left"}},
    {.id = {"right_trigger"}, .label = "Right trigger", .kind = HCK_analog_axis, .semantic_id = {"controller.shoulder_right"}});
// The Duke's face: triggers on top, the left stick above the d-pad, BACK and START between, the
// face buttons top right with white and black below them, the right stick bottom centre.
CT_LAYOUT_DESCRIPTION(controller_layout, "Xbox Controller", 13, 7.4f,
    CT_LAYOUT_SIZED("left_trigger", "LT", 0, 0, 2.6f, .7f),
    CT_LAYOUT_SIZED("right_trigger", "RT", 10.4f, 0, 2.6f, .7f),
    CT_LAYOUT_SIZED("left_stick_x", "", .2f, 1, 2.6f, 2.6f),
    CT_LAYOUT_SIZED("left_stick", "L3", .85f, 3.75f, 1.3f, .7f),
    CT_LAYOUT_SIZED("back", "BACK", 4.8f, 1.4f, 1.5f, .7f),
    CT_LAYOUT_SIZED("start", "START", 6.7f, 1.4f, 1.5f, .7f),
    CT_LAYOUT("y", "Y", 11, 1), CT_LAYOUT("x", "X", 10, 2),
    CT_LAYOUT("b", "B", 12, 2), CT_LAYOUT("a", "A", 11, 3),
    CT_LAYOUT_SIZED("white", "W", 9.9f, 4.3f, .9f, .8f),
    CT_LAYOUT_SIZED("black", "Bk", 11.2f, 4.6f, .9f, .8f),
    CT_LAYOUT("up", "Up", 3.5f, 3.6f), CT_LAYOUT("left", "Left", 2.5f, 4.6f),
    CT_LAYOUT("right", "Right", 4.5f, 4.6f), CT_LAYOUT("down", "Down", 3.5f, 5.6f),
    CT_LAYOUT_SIZED("right_stick_x", "", 6.6f, 3.6f, 2.6f, 2.6f),
    CT_LAYOUT_SIZED("right_stick", "R3", 7.25f, 6.35f, 1.3f, .7f));
CT_INTERFACES(controller_interfaces,
    CT_HID_INTERFACE("controls", "Xbox controller", HID_CONTROLLER,
        XBOX::USB::DEVICE::bind_controller_hid, controller_controls, controller_layout));
// The expansion slots on top of the controller: A (top) and B (bottom).
CT_PORTS(controller_slots,
    CT_PORT("slot.1", "Expansion slot A", "xbox.expansion_slot", XBOX::USB::DEVICE::bind_controller_slot),
    CT_PORT("slot.2", "Expansion slot B", "xbox.expansion_slot", XBOX::USB::DEVICE::bind_controller_slot));
CT_DEVICE_TYPE(xbox_controller, "xbox.controller", "Xbox Controller",
    CT_FACTORY(XBOX::USB::DEVICE::create_controller, XBOX::USB::DEVICE::release_controller),
    CT_POWER(XBOX::USB::DEVICE::power_on_controller, XBOX::USB::DEVICE::power_off_controller),
    CT_ENDPOINT_LIST(controller_endpoints), CT_PORT_LIST(controller_slots), CT_INTERFACE_LIST(controller_interfaces));
// A light gun (a Mad Catz Blaster's identity): aimed with the pointer over the picture; its trigger, B,
// START and d-pad. One expansion slot, A, on top of the gun.
CT_CONTROLS(light_gun_controls,
    {.id = {"up"}, .label = "Up", .semantic_id = {"lightgun.up"}},
    {.id = {"down"}, .label = "Down", .semantic_id = {"lightgun.down"}},
    {.id = {"left"}, .label = "Left", .semantic_id = {"lightgun.left"}},
    {.id = {"right"}, .label = "Right", .semantic_id = {"lightgun.right"}},
    {.id = {"trigger"}, .label = "Trigger", .semantic_id = {"lightgun.trigger"}},
    {.id = {"start"}, .label = "Start", .semantic_id = {"lightgun.start"}},
    {.id = {"b"}, .label = "B", .semantic_id = {"lightgun.b"}},
    {.id = {"reload"}, .label = "Reload", .semantic_id = {"lightgun.reload"}});
CT_LAYOUT_DESCRIPTION(light_gun_layout, "Xbox Light Gun", 7, 3.5f,
    {.control_id = {"up"}, .label = "Up", .x = 1, .y = 0},
    {.control_id = {"left"}, .label = "Left", .x = 0, .y = 1},
    {.control_id = {"right"}, .label = "Right", .x = 2, .y = 1},
    {.control_id = {"down"}, .label = "Down", .x = 1, .y = 2},
    {.control_id = {"start"}, .label = "Start", .x = 3.5f, .y = 1, .width = 1.5f},
    {.control_id = {"b"}, .label = "B", .x = 5.5f, .y = 0.5f, .width = 1.2f, .height = 1.2f},
    {.control_id = {"trigger"}, .label = "Trigger", .x = 5.5f, .y = 1.8f, .width = 1.2f, .height = 1.2f},
    {.control_id = {"reload"}, .label = "Reload", .x = 3.5f, .y = 2.5f, .width = 2.0f});
CT_INTERFACES(light_gun_interfaces,
    CT_HID_INTERFACE("aim", "Xbox light gun", HID_LIGHTGUN,
        XBOX::USB::DEVICE::bind_controller_hid, light_gun_controls, light_gun_layout));
CT_PORTS(light_gun_slots,
    CT_PORT("slot.1", "Expansion slot A", "xbox.expansion_slot", XBOX::USB::DEVICE::bind_controller_slot));
CT_DEVICE_TYPE(xbox_light_gun, "xbox.light_gun", "Xbox Light Gun",
    CT_FACTORY(XBOX::USB::DEVICE::create_light_gun, XBOX::USB::DEVICE::release_controller),
    CT_POWER(XBOX::USB::DEVICE::power_on_controller, XBOX::USB::DEVICE::power_off_controller),
    CT_ENDPOINT_LIST(controller_endpoints), CT_PORT_LIST(light_gun_slots), CT_INTERFACE_LIST(light_gun_interfaces));
// Capcom's Steel Battalion controller: on a controller port by itself (no hub, no slots). Its momentary buttons in
// report order, the five toggle switches (a press flips one), the tuner's and gear lever's steps, then its axes.
CT_ENDPOINTS(steel_battalion_endpoints,
    CT_ENDPOINT("usb", "xbox.controller_port", XBOX::USB::DEVICE::bind_steel_battalion_endpoint));
CT_CONTROLS(steel_battalion_controls,
    CT_CONTROL("main_weapon", "Main weapon", "steel_battalion.main_weapon"),
    CT_CONTROL("fire", "Fire (trigger)", "steel_battalion.fire"),
    CT_CONTROL("lock_on", "Lock on", "steel_battalion.lock_on"),
    CT_CONTROL("eject", "Eject", "steel_battalion.eject"),
    CT_CONTROL("cockpit_hatch", "Cockpit hatch", "steel_battalion.cockpit_hatch"),
    CT_CONTROL("ignition", "Ignition", "steel_battalion.ignition"),
    CT_CONTROL("start", "Start", "steel_battalion.start"),
    CT_CONTROL("open_close", "Multi monitor open/close", "steel_battalion.open_close"),
    CT_CONTROL("map_zoom", "Map zoom in/out", "steel_battalion.map_zoom"),
    CT_CONTROL("mode_select", "Mode select", "steel_battalion.mode_select"),
    CT_CONTROL("sub_monitor", "Sub monitor mode select", "steel_battalion.sub_monitor"),
    CT_CONTROL("zoom_in", "Main monitor zoom in", "steel_battalion.zoom_in"),
    CT_CONTROL("zoom_out", "Main monitor zoom out", "steel_battalion.zoom_out"),
    CT_CONTROL("fss", "F.S.S.", "steel_battalion.fss"),
    CT_CONTROL("manipulator", "Manipulator", "steel_battalion.manipulator"),
    CT_CONTROL("line_color", "Line color change", "steel_battalion.line_color"),
    CT_CONTROL("washing", "Washing", "steel_battalion.washing"),
    CT_CONTROL("extinguisher", "Extinguisher", "steel_battalion.extinguisher"),
    CT_CONTROL("chaff", "Chaff", "steel_battalion.chaff"),
    CT_CONTROL("tank_detach", "Tank detach", "steel_battalion.tank_detach"),
    CT_CONTROL("override", "Override", "steel_battalion.override"),
    CT_CONTROL("night_scope", "Night scope", "steel_battalion.night_scope"),
    CT_CONTROL("f1", "F1", "steel_battalion.f1"),
    CT_CONTROL("f2", "F2", "steel_battalion.f2"),
    CT_CONTROL("f3", "F3", "steel_battalion.f3"),
    CT_CONTROL("weapon_main", "Weapon control: main", "steel_battalion.weapon_main"),
    CT_CONTROL("weapon_sub", "Weapon control: sub", "steel_battalion.weapon_sub"),
    CT_CONTROL("magazine_change", "Magazine change", "steel_battalion.magazine_change"),
    CT_CONTROL("comm_1", "Comm 1", "steel_battalion.comm_1"),
    CT_CONTROL("comm_2", "Comm 2", "steel_battalion.comm_2"),
    CT_CONTROL("comm_3", "Comm 3", "steel_battalion.comm_3"),
    CT_CONTROL("comm_4", "Comm 4", "steel_battalion.comm_4"),
    CT_CONTROL("comm_5", "Comm 5", "steel_battalion.comm_5"),
    CT_CONTROL("sight_change", "Sight change (press)", "steel_battalion.sight_change"),
    CT_CONTROL("filter_control", "Toggle: filter control", "steel_battalion.filter_control"),
    CT_CONTROL("oxygen_supply", "Toggle: oxygen supply", "steel_battalion.oxygen_supply"),
    CT_CONTROL("fuel_flow_rate", "Toggle: fuel flow rate", "steel_battalion.fuel_flow_rate"),
    CT_CONTROL("buffer_material", "Toggle: buffer material", "steel_battalion.buffer_material"),
    CT_CONTROL("vt_location", "Toggle: VT-location measurement", "steel_battalion.vt_location"),
    CT_CONTROL("tuner_left", "Tuner: one step left", "steel_battalion.tuner_left"),
    CT_CONTROL("tuner_right", "Tuner: one step right", "steel_battalion.tuner_right"),
    CT_CONTROL("gear_down", "Gear: down", "steel_battalion.gear_down"),
    CT_CONTROL("gear_up", "Gear: up", "steel_battalion.gear_up"),
    {.id = {"aim_x"}, .label = "Aiming lever X", .kind = HCK_analog_axis, .semantic_id = {"steel_battalion.aim_x"}},
    {.id = {"aim_y"}, .label = "Aiming lever Y", .kind = HCK_analog_axis, .semantic_id = {"steel_battalion.aim_y"}},
    {.id = {"rotation"}, .label = "Rotation lever", .kind = HCK_analog_axis, .semantic_id = {"steel_battalion.rotation"}},
    {.id = {"sight_x"}, .label = "Sight change X", .kind = HCK_analog_axis, .semantic_id = {"steel_battalion.sight_x"}},
    {.id = {"sight_y"}, .label = "Sight change Y", .kind = HCK_analog_axis, .semantic_id = {"steel_battalion.sight_y"}},
    {.id = {"pedal_left"}, .label = "Left pedal (slide step)", .kind = HCK_analog_axis, .semantic_id = {"steel_battalion.pedal_left"}},
    {.id = {"pedal_middle"}, .label = "Middle pedal (brake)", .kind = HCK_analog_axis, .semantic_id = {"steel_battalion.pedal_middle"}},
    {.id = {"pedal_right"}, .label = "Right pedal (accelerator)", .kind = HCK_analog_axis, .semantic_id = {"steel_battalion.pedal_right"}},
    {.id = {"tuner"}, .label = "Tuner dial", .kind = HCK_analog_axis, .semantic_id = {"steel_battalion.tuner"}},
    {.id = {"gear"}, .label = "Gear lever", .kind = HCK_analog_axis, .semantic_id = {"steel_battalion.gear"}});
CT_INTERFACES(steel_battalion_interfaces,
    CT_CONTROL_INTERFACE("controls", "Steel Battalion controller", HID_CONTROLLER,
        XBOX::USB::DEVICE::bind_steel_battalion_hid, steel_battalion_controls));
CT_DEVICE_TYPE(xbox_steel_battalion, "xbox.steel_battalion", "Steel Battalion Controller",
    CT_FACTORY(XBOX::USB::DEVICE::create_steel_battalion, XBOX::USB::DEVICE::release_steel_battalion),
    CT_POWER(XBOX::USB::DEVICE::power_on_steel_battalion, XBOX::USB::DEVICE::power_off_steel_battalion),
    CT_ENDPOINT_LIST(steel_battalion_endpoints), CT_INTERFACE_LIST(steel_battalion_interfaces));
// The Xbox Communicator: a headset and microphone, in the top expansion slot (the voice driver's only slot).
CT_ENDPOINTS(communicator_endpoints, CT_ENDPOINT("usb", "xbox.expansion_slot", XBOX::USB::DEVICE::bind_communicator_endpoint));
CT_INTERFACES(communicator_interfaces,
    CT_INTERFACE("voice", "Headset and microphone", HID_VOICE, XBOX::USB::DEVICE::bind_communicator_voice));
CT_DEVICE_TYPE(xbox_communicator, "xbox.communicator", "Xbox Communicator",
    CT_FACTORY(XBOX::USB::DEVICE::create_communicator, XBOX::USB::DEVICE::release_communicator),
    CT_POWER(XBOX::USB::DEVICE::power_on_communicator, XBOX::USB::DEVICE::power_off_communicator),
    CT_ENDPOINT_LIST(communicator_endpoints), CT_INTERFACE_LIST(communicator_interfaces));
// The karaoke microphone module (the Music Mixer's and the karaoke games' microphone), in an expansion slot.
CT_INTERFACES(karaoke_microphone_interfaces,
    CT_INTERFACE("voice", "Microphone", HID_VOICE, XBOX::USB::DEVICE::bind_communicator_voice));
CT_DEVICE_TYPE(xbox_karaoke_microphone, "xbox.karaoke_microphone", "Xbox Karaoke Microphone",
    CT_FACTORY(XBOX::USB::DEVICE::create_karaoke_microphone, XBOX::USB::DEVICE::release_communicator),
    CT_POWER(XBOX::USB::DEVICE::power_on_communicator, XBOX::USB::DEVICE::power_off_communicator),
    CT_ENDPOINT_LIST(communicator_endpoints), CT_INTERFACE_LIST(karaoke_microphone_interfaces));
// A memory unit: an 8 MB card.
CT_ENDPOINTS(memory_unit_endpoints, CT_ENDPOINT("usb", "xbox.expansion_slot", XBOX::USB::DEVICE::bind_memory_unit_endpoint));
CT_EXTENSIONS(memory_unit_extensions, ".bin");
CT_RESOURCES(memory_unit_resources, CT_RUNTIME_BUFFERED_RESOURCE("flash", "Memory unit card", memory_unit_extensions));
CT_INTERFACES(memory_unit_interfaces,
    CT_RESOURCE_INTERFACE("storage", "Memory unit storage", HID_REMOVABLE_STORAGE,
        XBOX::USB::DEVICE::bind_memory_unit_storage, "flash"));
CT_DEVICE_TYPE(xbox_memory_unit, "xbox.memory_unit", "Xbox Memory Unit",
    CT_FACTORY(XBOX::USB::DEVICE::create_memory_unit, XBOX::USB::DEVICE::release_memory_unit),
    CT_POWER(XBOX::USB::DEVICE::power_on_memory_unit, XBOX::USB::DEVICE::power_off_memory_unit),
    CT_ENDPOINT_LIST(memory_unit_endpoints), CT_INTERFACE_LIST(memory_unit_interfaces),
    CT_RESOURCE_LIST(memory_unit_resources));
CT_PORTS(ports,
    CT_PORT("controller.1", "Controller port 1", "xbox.controller_port", XBOX::USB::bind_controller_port),
    CT_PORT("controller.2", "Controller port 2", "xbox.controller_port", XBOX::USB::bind_controller_port),
    CT_PORT("controller.3", "Controller port 3", "xbox.controller_port", XBOX::USB::bind_controller_port),
    CT_PORT("controller.4", "Controller port 4", "xbox.controller_port", XBOX::USB::bind_controller_port));
// A .chd only when it holds a DVD (chdman createdvd): the front end reads its metadata.
CT_EXTENSIONS(dvd_extensions, ".iso", ".xiso", ".cci", ".cso", ".zso", ".chd", ".xbe"); // (.xbe: default.xbe, of a game's files in a folder)
// The console's hard disk: the dashboard on C:, saves on E:.
CT_EXTENSIONS(machine_extensions, ".qcow2");
CT_RESOURCES(resources,
    CT_MEDIA_RESOURCE("optical_disc", "DVD image", dvd_extensions),
    CT_FRONTEND_DISK_RESOURCE("hard_disk", "Xbox hard disk", CAP_power_on, machine_extensions, {}),
    CT_FIRMWARE_RESOURCE("firmware", "Xbox firmware"));
CT_INTERFACES(interfaces,
    CT_RESOURCE_INTERFACE("optical_drive", "DVD drive", HID_DISC_DRIVE,
        CT_BIND(XBOX::core, pios.optical_drive), "optical_disc"),
    CT_RESOURCE_INTERFACE("hard_disk_drive", "Hard disk", HID_DISC_DRIVE,
        CT_BIND(XBOX::core, pios.hard_disk), "hard_disk"),
    CT_INTERFACE("audio", "PCM audio output", HID_AUDIO_CHANNEL, CT_BIND(XBOX::core, pios.audio)),
    CT_INTERFACE("rtc", "MCPX RTC", HID_RTC, CT_BIND(XBOX::core, pios.rtc)),
    CT_CONTROL_INTERFACE("chassis", "Console controls", HID_CHASSIS,
        CT_BIND(XBOX::core, pios.chassis), catalog_hid::power_reset_controls),
    CT_INTERFACE("display", "TV output (NV2A pending)", HID_DISPLAY, CT_BIND(XBOX::core, pios.display)));
DEVICE_WITH_PORTS("xbox.console", "Xbox");
// Complex 4627's version 1.03.
static constexpr std::string_view complex_4627_alternates[]{
    "1de4c87effe40d44f95581d204f9fa0600fbd5fe2171692316dcf97af0f4113f"};
CT_FIRMWARE_FILES(firmware_files,
    // The Complex 4627 flash image (1 MiB).
    CT_FIRMWARE_FILE_OR("Complex_4627.bin", "34f1c8ded59116436065783f8ad2ef0939df3cbfc76277ec9e5c41bf9ccb93cd",
        complex_4627_alternates, "Xbox flash BIOS"),
    CT_FIRMWARE_FILE("mcpx_1.0.bin", "e99e3a772bf5f5d262786aee895664eb96136196e37732fe66e14ae062f20335", "MCPX 1.0 boot ROM"),
    // Saves that cannot be copied to another console are signed with its HDD key.
    CT_OPTIONAL_FIRMWARE_FILE("eeprom.bin", "", "Console EEPROM image (new machines generate one without it)"));
CT_FIRMWARE(firmware, "xbox", firmware_files);
// Settings shows them with the Xbox's options. They are machine configuration: read when a game starts, and part
// of the machine's hash, which input recordings check.
CT_CONFIG_FIELDS(configuration,
    {.id = {"memory_overhead_percent"}, .label = "MMU/cache cycle overhead (%)", .kind = CVK_integer,
        .default_integer = 5, .has_integer_range = true, .minimum_integer = 0, .maximum_integer = 100,
        .help = "What the CPU's MMU and caches add to each instruction's cycles: how fast the game's CPU runs "
                "against the rest of the console in LLE timing. Applies when a game next starts."},
    {.id = {"debug_serial"}, .label = "Development serial port", .kind = CVK_boolean, .default_integer = 0,
        .help = "A development kit's serial port, which debug kernels and test programs write to (a retail "
                "console has none). Only a diagnostic build records what they write. Applies when a game next "
                "starts."});
CT_LAUNCH_RESOURCES(launch_resources,
    CT_LAUNCH_RESOURCE("disc", "DVD image", "xbox.console", "optical_disc"),
    CT_LAUNCH_RESOURCE("hard_disk", "Hard disk", "xbox.console", "hard_disk"));
CT_OPTION_CHOICES(timing_choices,
    CT_CHOICE("lle", "LLE", 0),
    CT_CHOICE("hle_uncapped", "HLE/uncapped", 2),
    CT_CHOICE("hle_paced", "HLE/paced", 1));
CT_OPTION_CHOICES(drive_timing_choices,
    CT_CHOICE("instant", "Instant (buggy)", 0),
    CT_CHOICE("fast", "Fast", 1),
    CT_CHOICE("realistic", "Realistic", 2));
CT_OPTION_CHOICES(render_scale_choices,
    CT_CHOICE("auto", "Auto (Performance)", 0),
    CT_CHOICE("auto_quality", "Auto (Quality)", 99),
    CT_CHOICE("1x", "1x", 1),
    CT_CHOICE("1.5x", "1.5x", 109),
    CT_CHOICE("1.67x", "1.67x", 110),
    CT_CHOICE("2x", "2x", 2),
    CT_CHOICE("3x", "3x", 3),
    CT_CHOICE("4x", "4x", 4),
    CT_CHOICE("5x", "5x", 5),
    CT_CHOICE("6x", "6x", 6),
    CT_CHOICE("7x", "7x", 7),
    CT_CHOICE("8x", "8x", 8));
CT_OPTION_CHOICES(scaling_choices,
    CT_CHOICE("sharp_bilinear", "Sharp bilinear", 0),
    CT_CHOICE("bilinear", "Bilinear", 1),
    CT_CHOICE("nearest", "Nearest neighbour", 2));
CT_OPTION_CHOICES(rendering_choices,
    CT_CHOICE("fast", "Fast", 0),
    CT_CHOICE("accurate", "Accurate", 1));
// (0 was "Attempt to detect", gone 2026-12-24: one still saved counts as Off.)
CT_OPTION_CHOICES(tiny_blur_target_choices,
    CT_CHOICE("scale_all", "Off (scale all)", 1),
    CT_CHOICE("both", "Draw both", 2),
    CT_CHOICE("shrink", "Shrink when read", 3));
CT_OPTION_CHOICES(ssaa_choices,
    CT_CHOICE("off", "Off", 1),
    CT_CHOICE("2x2", "4x (2x2)", 2),
    CT_CHOICE("4x4", "16x (4x4)", 4));
// The dashboard's console settings, written into the EEPROM where games read them.
CT_OPTION_CHOICES(video_mode_choices,
    CT_CHOICE("dashboard", "Dashboard", 0),
    CT_CHOICE("normal", "Normal (4:3)", 1),
    CT_CHOICE("letterbox", "Letterbox", 2),
    CT_CHOICE("widescreen", "Widescreen (anamorphic 16:9)", 3),
    CT_CHOICE("automatic", "Automatic (widescreen where the game supports it)", 4));
CT_OPTION_CHOICES(surround_51_choices,
    CT_CHOICE("on", "On", 1),
    CT_CHOICE("off", "Off (stereo)", 0));
CT_OPTION_CHOICES(audio_endpoint_choices,
    CT_CHOICE("automatic", "Automatic (detected)", 0),
    CT_CHOICE("headphones", "Headphones", 1),
    CT_CHOICE("speakers", "Speakers", 2));
// How the 5.1 plays on two channels: Symphony's own renders, or the operating system's spatial audio.
#if defined(_WIN32) || defined(__APPLE__)
CT_OPTION_CHOICES(headphones_downmix_choices,
    CT_CHOICE("binaural", "Symphony binaural", 0),
    CT_CHOICE("fold", "Symphony fold", 1),
    CT_CHOICE("os", "Operating system", 2));
CT_OPTION_CHOICES(speakers_downmix_choices,
    CT_CHOICE("fold", "Symphony fold", 1),
    CT_CHOICE("os", "Operating system", 2));
#else
CT_OPTION_CHOICES(headphones_downmix_choices,
    CT_CHOICE("binaural", "Symphony binaural", 0),
    CT_CHOICE("fold", "Symphony fold", 1));
CT_OPTION_CHOICES(speakers_downmix_choices,
    CT_CHOICE("fold", "Symphony fold", 1));
#endif
#if defined(_WIN32) || defined(__APPLE__)
CT_OPTION_CHOICES(headphones_spatial_choices,
    CT_CHOICE("automatic", "Automatic", 0),
    CT_CHOICE("binaural", "Built-in Binaural", 1),
    CT_CHOICE("os_spatial", "OS Spatial Audio", 2),
    CT_CHOICE("discrete_51", "Discrete 5.1 passthrough", 3),
    CT_CHOICE("game_stereo", "Stereo (the game's own mix)", 4));
#else
CT_OPTION_CHOICES(headphones_spatial_choices,
    CT_CHOICE("automatic", "Automatic", 0),
    CT_CHOICE("binaural", "Built-in Binaural", 1),
    CT_CHOICE("discrete_51", "Discrete 5.1 passthrough", 3),
    CT_CHOICE("game_stereo", "Stereo (the game's own mix)", 4));
#endif
CT_OPTION_CHOICES(head_tracking_choices,
    CT_CHOICE("off", "Off", 0),
    CT_CHOICE("macos", "macOS (recentres itself)", 1),
    CT_CHOICE("emusyne", "Emusyne (macOS 14+, Motion & Fitness access)", 2));
CT_OPTION_CHOICES(speakers_layout_choices,
    CT_CHOICE("automatic", "Automatic", 0),
    CT_CHOICE("stereo", "Stereo (2.0, the 5.1 folded down)", 1),
    CT_CHOICE("surround_51", "5.1 Surround", 2),
    CT_CHOICE("game_stereo", "Stereo (the game's own mix)", 3));
CT_OPTION_CHOICES(dsp_emulation_choices,
    CT_CHOICE("automatic", "Automatic", -1),
    CT_CHOICE("emulated", "On (accurate)", 1),
    CT_CHOICE("symphony", "Symphony (performance, built-in reverb)", 2),
    CT_CHOICE("off", "Off (performance, dry)", 0));
CT_OPTION_CHOICES(disc_loading_choices,
    CT_CHOICE("auto", "Automatic", 5),
    CT_CHOICE("async", "Into memory in the background", 0),
    CT_CHOICE("ram", "Into memory before it starts", 2),
    CT_CHOICE("ahead", "Read ahead (system's file cache)", 4),
    CT_CHOICE("stream", "Read as needed (minimal memory)", 3));
CT_OPTION_CHOICES(network_choices,
    CT_CHOICE("off", "No cable", 0),
    CT_CHOICE("internet", "Internet", 1),
    CT_CHOICE("insignia", "Internet with Insignia (Xbox Live)", 2));
CT_OPTION_CHOICES(hd_mode_choices,
    CT_CHOICE("dashboard", "Dashboard", 0),
    CT_CHOICE("none", "None", 1),
    CT_CHOICE("480p", "480p", 2),
    CT_CHOICE("720p", "480p and 720p", 3),
    CT_CHOICE("1080i", "480p, 720p and 1080i", 4));
CT_OPTION_CHOICES(audio_mode_choices,
    CT_CHOICE("dashboard", "Dashboard", 0),
    CT_CHOICE("stereo", "Stereo", 1),
    CT_CHOICE("mono", "Mono", 2),
    CT_CHOICE("surround", "Dolby Surround", 3));
CT_OPTION_CHOICES(digital_audio_choices,
    CT_CHOICE("dashboard", "Dashboard", 0),
    CT_CHOICE("off", "Off", 1),
    CT_CHOICE("dolby_digital", "Dolby Digital", 2),
    CT_CHOICE("dolby_digital_dts", "Dolby Digital and DTS", 3));
CT_OPTION_CHOICES(time_zone_choices, CT_CHOICE("dashboard", "Dashboard", 0), CT_CHOICE("host", "This computer's", 1));
CT_OPTION_CHOICES(pal60_choices,
    CT_CHOICE("on", "On (50 or 60 Hz)", 0),
    CT_CHOICE("off", "Off (50 Hz only)", 1),
    CT_CHOICE("dashboard", "Dashboard", 2));
CT_OPTION_CHOICES(language_choices,
    CT_CHOICE("dashboard", "Dashboard", 0),
    CT_CHOICE("english", "English", 1),
    CT_CHOICE("japanese", "Japanese", 2),
    CT_CHOICE("german", "German", 3),
    CT_CHOICE("french", "French", 4),
    CT_CHOICE("spanish", "Spanish", 5),
    CT_CHOICE("italian", "Italian", 6),
    CT_CHOICE("korean", "Korean", 7),
    CT_CHOICE("chinese", "Chinese (Traditional)", 8),
    CT_CHOICE("portuguese", "Portuguese", 9));
CT_OPTION_CHOICES(region_choices,
    CT_CHOICE("automatic", "Automatic (the game's)", 4),
    CT_CHOICE("machine", "Machine's own", 0),
    CT_CHOICE("north_america", "North America (NTSC)", 1),
    CT_CHOICE("japan", "Japan (NTSC-J)", 2),
    CT_CHOICE("europe", "Europe (PAL)", 3));
// The AV cable the console reports (the SMC's AV pack): composite has no digital audio out; the
// Advanced (S-Video) and HDTV (component) packs have an optical out, and HDTV adds 480p-1080i.
CT_OPTION_CHOICES(av_pack_choices,
    CT_CHOICE("composite", "Standard (composite)", 0),
    CT_CHOICE("svideo", "Advanced (S-Video, optical out)", 1),
    CT_CHOICE("hdtv", "HDTV (component, optical out)", 2));
CT_OPTION_CHOICES(gpu_speed_choices,
    CT_CHOICE("host", "This computer's", 1),
    CT_CHOICE("2x", "2x as fast", 2),
    CT_CHOICE("3x", "3x as fast", 3),
    CT_CHOICE("4x", "4x as fast", 4),
    CT_CHOICE("8x", "8x as fast", 8));
CT_OPTIONS(options,
    CT_CORE_OPTION_CHOICE("xbox_timing", "Timing", 2, timing_choices,
        CT_OPTION_NOT_RECORDED, CT_OPTION_CATEGORY("Timing"),
        CT_OPTION_HELP("LLE: exact device timing, slower. HLE: real time, uncapped or held to "
                       "the Xbox's speed (paced). Applies at the next frame."),
        CT_OPTION_LEAVE_WARNING("Uncapped is the intended experience and this may degrade your performance.")),
    CT_FRONTEND_OPTION_CHOICE("chd_mode", "Game disc loading", 5, disc_loading_choices, CT_OPTION_POWER_ON,
        CT_OPTION_CATEGORY("Storage"),
        CT_OPTION_HELP("How the game disc reaches memory. Automatic: in the background if the disc is under "
                       "a quarter of this computer's memory, otherwise read ahead. In the background: it "
                       "loads while the game runs. Before it starts: the game waits for it. Read ahead: "
                       "the system's file cache holds what fits, and drops it when other programs need "
                       "the memory. Read as needed: no memory used, but a slow drive can stutter.")),
    CT_FRONTEND_OPTION_CHOICE("render_scale", "Render scale", 0, render_scale_choices, CT_OPTION_NOT_RECORDED,
        CT_OPTION_CATEGORY("Graphics"),
        CT_OPTION_HELP("The 3D's size as a multiple of the Xbox's resolution. Auto (Performance): the size "
                       "nearest the window's own pixels, a whole number from 2x up (2x at 1080p, 3x at 1440p; "
                       "on a Steam Deck 1.5x for a 16:9 game, 1.67x for a 4:3 one). Auto "
                       "(Quality): the smallest of 1x, 1.5x, 1.67x, 2x, 3x and 4x that covers the window, "
                       "which may draw more than it shows. Either goes a step lower while the GPU cannot keep "
                       "up (on Linux it follows the window's size only); if its changes cause stutter it turns itself off for the "
                       "game (on an integrated GPU at the step at or over 720 lines). A fixed "
                       "scale (up to 8x) stays put "
                       "however the GPU copes. Chosen while a game "
                       "runs, it is that game's.")),
    CT_FRONTEND_OPTION_CHOICE("scaling", "Scaling", 0, scaling_choices, CT_OPTION_NOT_RECORDED,
        CT_OPTION_CATEGORY("Graphics"),
        CT_OPTION_HELP("How the picture is scaled to the screen. Sharp bilinear: each pixel stays a crisp "
                       "block, with soft edges a screen pixel wide where the scale is not a whole multiple. "
                       "Bilinear: smooth. Nearest neighbour: blocks, uneven where the scale is not whole. "
                       "A render scale that matches the screen (Auto (Performance) on a Steam Deck) "
                       "shows the same under all three; a larger one is averaged down.")),
    CT_FRONTEND_OPTION_CHOICE("ssaa", "Supersampling", 1, ssaa_choices, CT_OPTION_NOT_RECORDED,
        CT_OPTION_CATEGORY("Graphics"),
        CT_OPTION_HELP("Draw the 3D at 4 (2x2) or 16 (4x4) samples a pixel: smoother edges, at 4 or "
                       "16 times the GPU work. With the render scale, up to 16x the Xbox's resolution "
                       "across, as far as the GPU's largest image holds the game's targets: 8x with "
                       "16x supersampling draws as 8x with 4x.")),
    CT_FRONTEND_OPTION_CHOICE("rendering", "Rendering", 0, rendering_choices, CT_OPTION_NOT_RECORDED,
        CT_OPTION_CATEGORY("Graphics"),
        CT_OPTION_HELP("Fast: the GPU's quicker arithmetic. Accurate: exact shader arithmetic, so "
                       "effects drawn in several passes (glows, blurs) keep their colours, and above 1x "
                       "the edges of what a game draws sampled as at 1x, so no line of stray colour "
                       "along them. About 10% more GPU time. Blinx 2 gets the edges under Fast too. "
                       "Applies when Emusyne next starts.")),
    CT_FRONTEND_OPTION_CHOICE("tiny_blur_targets", "Tiny blur targets", 1, tiny_blur_target_choices,
        CT_OPTION_NOT_RECORDED, CT_OPTION_CATEGORY("Graphics"),
        CT_OPTION_HELP("The small pictures a game shrinks its scene into for glows, blooms and blurs. Off (scale all), "
                       "the default: every picture is drawn at the render scale, so glows and blurs come out sharper "
                       "and narrower than on the console. Draw both: above 1x, each small picture is drawn at the render "
                       "scale and again at the Xbox's size, and a rectangle drawing it back over the scene (and the CPU) "
                       "takes the Xbox-size one, anything else the full-scale one. Shrink when read: "
                       "above 1x, every picture is still drawn at the render scale, but where a glow or a blur is made "
                       "from one, or drawn back over the scene, it is shrunk to the Xbox's size first, so it is as soft "
                       "and as wide as on the console. Switches live.")),
    CT_FRONTEND_OPTION_CHOICE("surround_51", "5.1 surround sound", 1, surround_51_choices,
        CT_OPTION_NOT_RECORDED, CT_OPTION_CATEGORY("Audio"),
        CT_OPTION_HELP("On: the console says Dolby Digital and the game's 5.1 plays: as 5.1 on an output "
                       "with more channels, folded to stereo on one with two (Headphones and Speakers "
                       "below). Off: the console says Stereo and its own stereo plays. Changes the "
                       "console's settings: applies when a game next starts.")),
    CT_FRONTEND_OPTION_CHOICE("audio_endpoint", "Listening on", 0, audio_endpoint_choices,
        CT_OPTION_NOT_RECORDED, CT_OPTION_CATEGORY("Audio"),
        CT_OPTION_HELP("Headphones or speakers. Automatic: as Windows or macOS reports the output, and it "
                       "follows a change; speakers on Linux and Android. Switches live.")),
    CT_FRONTEND_OPTION_CHOICE("headphones_downmix", "Headphones", 0, headphones_downmix_choices,
        CT_OPTION_NOT_RECORDED, CT_OPTION_CATEGORY("Audio"),
        CT_OPTION_HELP("The 5.1 on headphones. Symphony binaural: around you, Emusyne's own render. "
                       "Symphony fold: the 5.1 folded to stereo (ITU-R BS.775). Operating system: Apple's "
                       "Spatial Audio (with head tracking) or Windows Sonic / Dolby Atmos; Symphony "
                       "binaural where it is off. Switches live.")),
    CT_FRONTEND_OPTION_CHOICE("head_tracking", "Head tracking (AirPods)", 1, head_tracking_choices,
        CT_OPTION_NOT_RECORDED, CT_OPTION_CATEGORY("Audio"),
        CT_OPTION_HELP("With head-tracking headphones the sound stays put as you turn. macOS: "
                       "the system tracks and recentres. Emusyne: Emusyne tracks (it asks for "
                       "Motion access; Recenter Head Tracking sets the front)."),
        CT_OPTION_REQUIRES("frontend.head_tracking")),
    CT_FRONTEND_OPTION_CHOICE("speakers_downmix", "Speakers", 1, speakers_downmix_choices,
        CT_OPTION_NOT_RECORDED, CT_OPTION_CATEGORY("Audio"),
        CT_OPTION_HELP("The 5.1 on speakers. An output with more than two channels (5.1, 7.1) plays it as "
                       "5.1. On two: Symphony fold, the 5.1 folded to stereo (ITU-R BS.775), or Operating "
                       "system: Apple's spatial audio, or Windows' where the output offers it (else the "
                       "fold). Switches live.")),
    CT_FRONTEND_OPTION_CHOICE("headphones_spatial", "Headphone route", 0, headphones_spatial_choices,
        CT_OPTION_NOT_RECORDED, CT_OPTION_CATEGORY("Audio"),
        CT_OPTION_HELP("Overrides 5.1 surround sound and Headphones on headphones. Automatic: those decide.\n"
                       "Built-in Binaural and OS Spatial Audio render the 5.1 around you. Discrete 5.1 sends "
                       "raw surround to external sound cards or virtualizers. Stereo: the console's own stereo. "
                       "Switches live where the game's channels stay the same.")),
    CT_FRONTEND_OPTION_CHOICE("speakers_layout", "Speaker route", 0, speakers_layout_choices,
        CT_OPTION_NOT_RECORDED, CT_OPTION_CATEGORY("Audio"),
        CT_OPTION_HELP("Overrides 5.1 surround sound and Speakers on speakers. Automatic: those decide. "
                       "Stereo (2.0, the 5.1 folded down): the 5.1 folded by Emusyne. 5.1 Surround: the "
                       "output's channels (on macOS Apple's spatial audio). Stereo (the game's own mix): the "
                       "console's stereo. Switches live where the game's channels stay the same.")),
    CT_CORE_OPTION_BOOL("xbox_sensaura_xtc", "Sensaura 3D Speaker XTC", 0,
        CT_OPTION_CATEGORY("Audio"),
        CT_OPTION_HELP("On speakers: the console set to Stereo, for the games that then use Sensaura's "
                       "2-speaker 3D crosstalk cancellation, played as the console's stereo instead of 5.1. "
                       "Best for desktop stereo speakers. Applies when a game next starts.")),
    CT_CORE_OPTION_CHOICE("xbox_dsp_emulation", "Audio DSPs", 1, dsp_emulation_choices,
        CT_OPTION_CATEGORY("Audio"),
        CT_OPTION_HELP("The console's two audio DSPs. On: the game's effects (reverb, filters) as the "
                       "console plays them. Symphony, for slow computers: the DSPs off, and a built-in "
                       "reverb (not the console's) fed by the game's effect sends. Off: the DSPs off, every "
                       "sound plays without effects. Automatic: On, or Symphony on low-power computers. "
                       "Switches at once; effects a game set while off return when it sets them again."),
        CT_OPTION_LEGACY_VALUE(1)),
    CT_CORE_OPTION_CHOICE("xbox_region", "Console region", 4, region_choices,
        CT_OPTION_CATEGORY("Console"),
        CT_OPTION_HELP("The console's region and TV standard. Automatic: the region the game "
                       "disc says it is for (North America first where it allows several); "
                       "without a disc, the machine's own. A game from another region can "
                       "refuse to start or restart itself. Applies at the next restart."),
        CT_OPTION_LEGACY_VALUE(0)),
    CT_CORE_OPTION_CHOICE("xbox_network", "Network", 0, network_choices,
        CT_OPTION_NOT_RECORDED, CT_OPTION_CATEGORY("Console"),
        CT_OPTION_HELP("Plugs in the console's network cable: it reaches the internet through "
                       "this computer, nothing to set up here. With Insignia, the console looks up "
                       "Xbox Live at Insignia, its fan-run revival (register the console once with "
                       "Insignia's Setup Assistant). Online play runs in real time: use Timing "
                       "HLE/uncapped or HLE/paced. Switches at once, like the cable.")),
    CT_CORE_OPTION_CHOICE("xbox_language", "Language", 0, language_choices,
        CT_OPTION_CATEGORY("Dashboard Overrides"),
        CT_OPTION_HELP("The console's language, which games start in if their disc has it. Dashboard: the "
                       "console's own setting. Applies at the next restart."),
        CT_OPTION_LEGACY_VALUE(0)),
    CT_CORE_OPTION_CHOICE("xbox_video_mode", "Video mode", 4, video_mode_choices,
        CT_OPTION_CATEGORY("Dashboard Overrides"),
        CT_OPTION_HELP("The dashboard's video setting. Widescreen: games that support it draw "
                       "16:9. Automatic: widescreen for the games known to support it. "
                       "Applies at the next restart."),
        CT_OPTION_LEGACY_VALUE(0)),
    CT_CORE_OPTION_CHOICE("xbox_pal60", "PAL60", 0, pal60_choices,
        CT_OPTION_CATEGORY("Dashboard Overrides"),
        CT_OPTION_HELP("A European (PAL) console's 60 Hz mode, the dashboard's PAL60 switch. On: games "
                       "that offer 60 Hz run at it. Off: 50 Hz only, the games' PAL versions (some run "
                       "slower). Dashboard: the console's own setting. Applies at the next restart."),
        CT_OPTION_LEGACY_VALUE(0)),
    CT_CORE_OPTION_CHOICE("xbox_hd_modes", "HDTV modes", 1, hd_mode_choices,
        CT_OPTION_CATEGORY("Dashboard Overrides"),
        CT_OPTION_HELP("The progressive and HD modes the TV accepts (games use them only with "
                       "the HDTV pack). Applies at the next restart."),
        CT_OPTION_LEGACY_VALUE(0)),
    CT_CORE_OPTION_CHOICE("xbox_audio_mode", "Audio mode", 1, audio_mode_choices,
        CT_OPTION_CATEGORY("Dashboard Overrides"),
        CT_OPTION_HELP("The dashboard's audio mode; overrides 5.1 surround sound's. Dolby Surround: "
                       "the stereo output carries the Lt/Rt surround matrix, for a Pro Logic decoder. "
                       "Applies at the next restart."),
        CT_OPTION_LEGACY_VALUE(0)),
    CT_CORE_OPTION_CHOICE("xbox_digital_audio", "Digital audio", 1, digital_audio_choices,
        CT_OPTION_CATEGORY("Dashboard Overrides"),
        CT_OPTION_HELP("Dolby Digital and DTS on the optical output (needs an AV pack with one); "
                       "overrides 5.1 surround sound's. With Dolby Digital the stereo output carries the "
                       "Lt/Rt surround matrix. Applies at the next restart."),
        CT_OPTION_LEGACY_VALUE(0)),
    CT_CORE_OPTION_CHOICE("xbox_time_zone", "Time zone", 1, time_zone_choices,
        CT_OPTION_CATEGORY("Dashboard Overrides"),
        CT_OPTION_HELP("This computer's time zone and daylight-saving rules, or the "
                       "dashboard's. Applies at the next restart."),
        CT_OPTION_LEGACY_VALUE(0)),
    CT_CORE_OPTION_BOOL("xbox_fast_sse", "Fast SSE", 0, CT_OPTION_NOT_RECORDED,
        CT_OPTION_CATEGORY("Advanced"),
        CT_OPTION_HELP("Skip the rare SSE exception flags the Xbox's CPU would set: a little "
                       "faster; a game that reads them can go wrong. Applies at the next "
                       "frame.")),
    CT_CORE_OPTION_CHOICE("xbox_drive_timing", "Drive timing", 1, drive_timing_choices,
        CT_OPTION_CATEGORY("Advanced"),
        CT_OPTION_HELP("When hard disk and DVD reads finish. Fast: right after the request. "
                       "Realistic: as slow as the console's drives: the hard disk's seeks and "
                       "spin, and the DVD's, which also spins up before it reads a disc (after "
                       "power-on and when its tray closes). Instant: inside the request (breaks "
                       "some loading screens).")),
    CT_FRONTEND_OPTION_BOOL("gpu_vertex_copies", "Vertex copies on the GPU", 0, CT_OPTION_NOT_RECORDED,
        CT_OPTION_CATEGORY("Advanced"),
        CT_OPTION_HELP("Vertices a game has not changed since an earlier frame stay on the GPU, which "
                       "copies them where the draws need them, instead of the CPU copying them again: "
                       "less CPU work in scenes with many draws, a little more GPU work. The picture is "
                       "the same. Where the Xbox's CPU runs in a hypervisor (Windows, Linux). Applies "
                       "when a game next starts.")),
    CT_CORE_OPTION_CHOICE("xbox_gpu_speed", "GPU speed (testing)", 1, gpu_speed_choices,
        CT_OPTION_NOT_RECORDED, CT_OPTION_CATEGORY("Advanced"),
        CT_OPTION_HELP("For testing: the game sees the GPU's work done this many times faster "
                       "than this computer's GPU does it, in HLE timing. What the GPU really "
                       "takes beyond that falls behind. Applies at once.")),
    CT_CORE_OPTION_BOOL("xbox_cpu_cycles", "Count CPU cycles (uncapped)", 1,
        CT_OPTION_NOT_RECORDED, CT_OPTION_CATEGORY("Advanced"),
        CT_OPTION_HELP("Uncapped HLE: count the CPU's modeled cycles, for measuring its speed (MHz, "
                       "behind). The game never sees them either way. Applies at the next frame.")),
    CT_CORE_OPTION_CHOICE("xbox_av_pack", "AV pack", 0, av_pack_choices,
        CT_OPTION_CATEGORY("Advanced"),
        CT_OPTION_HELP("The AV cable the console has. Digital audio needs the Advanced or HDTV pack, 480p "
                       "and HD modes the HDTV pack. Applies at the next restart."),
        CT_OPTION_LEGACY_VALUE(0)));
MODES(CT_CORE_MODE("xbox.lle", "Xbox", jsm::systems::XBOX, "xbox.console",
    CT_MODE_CONFIGURATION(configuration), CT_MODE_OPTIONS(options), CT_MODE_FIRMWARE(firmware),
    CT_MODE_LAUNCH_RESOURCES(launch_resources)));
FAMILY("xbox", "Microsoft Xbox", "Microsoft");
}

REGISTER_HARDWARE(xbox, family, device, controller_contract, expansion_contract, xbox_controller, xbox_light_gun,
                  xbox_steel_battalion, xbox_memory_unit, xbox_communicator, xbox_karaoke_microphone);
bool xbox_system_config_from_request(const machine_construction_request &request,
    system_config &config, configuration_error &error) {
    error.clear();
    if (!request.family || request.family->id != catalog_id{"xbox"} || !request.mode ||
        request.mode->id != catalog_id{"xbox.lle"})
        return configuration_fail(error, CFE_unknown_mode, "xbox.lle", "not an Xbox construction request");
    const auto *overhead = request.configuration.find("memory_overhead_percent");
    const auto *serial = request.configuration.find("debug_serial");
    if (!overhead || !serial || overhead->value.integer < 0 || overhead->value.integer > 100)
        return configuration_fail(error, CFE_unsupported_mode, "xbox.lle", "invalid Xbox construction configuration");
    config = {};
    config.xbox_memory_overhead_percent = static_cast<i32>(overhead->value.integer);
    config.xbox_debug_serial = serial->value.integer != 0;
    return true;
}
