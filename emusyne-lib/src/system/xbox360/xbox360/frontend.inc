u32 core::step_master(u32 cycles) {
    run_cpu(cycles);
    return 0;
}

void core::get_framevars(framevars &out) {
    out = {};
    out.master_frame = frames;
    out.master_cycle = machine_cycles;
}

// A wired controller in the first front USB port from power-on, as a console is played: the
// dashboard's first-run setup waits for one.
bool core::populate_hardware_session(emulation_session &session, u64 root_device_id, session_error &error) {
    const hardware_catalog &catalog = get_hardware_catalog();
    const device_type_description *controller = catalog.find_device_type({"xbox360.controller"});
    if (!controller) {
        error.kind = SEK_unknown_device_type;
        error.item_id = "xbox360.controller";
        error.message = "Xbox 360 controller type is not registered";
        return false;
    }
    device_instance *pad = session.create_independent_device(*controller, 0, error);
    return pad && session.attach(root_device_id, {"usb.front.1"}, pad->id, {"usb"}, DR_attached, error);
}
