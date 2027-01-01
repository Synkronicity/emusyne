// Real mode's chains asked whether keys fold (machine::fold_keys): folded, not for HRMOR's view, not
// for a VSID-0 TLB entry (the profile's line).
std::atomic<u64> fold_gate_counts[3]{};

// The picture: 720p until the GPU sets its own mode.
// The largest picture the output buffer holds (1080i/1080p's 1920x1080), and the picture before the
// CRTC is programmed.
static constexpr u32 MAX_PICTURE_WIDTH = 1920, MAX_PICTURE_HEIGHT = 1080, FIRST_WIDTH = 1280, FIRST_HEIGHT = 720;

core::core() {
    // The cycle tally (PPC::jit::cycle_tally), for each thread's speed on screen: on unless
    // XBOX360_CYCLE_TALLY=0, or under the MIR tier (its blocks do not count yet, and the tally
    // refuses links into them).
    if (const char *v = test_env("XBOX360_CYCLE_TALLY"); v && *v == '0') PPC::jit::cycle_tally = false;
    if (PPC::jit::mir_tier_mode()) PPC::jit::cycle_tally = false;
    if (const char *v = test_env("XBOX360_BLOCK_COUNT")) PPC::jit::block_count = *v != '0';
    std::snprintf(label, sizeof label, "Xbox 360");
    kind = jsm::systems::XBOX360;
    has.load_BIOS = true;
    has.set_audio_ring = true;
    for (u32 t = 0; t < THREADS; ++t) {
        PPC::core &c = threads[t];
        c.mem.ctx = this;
        c.mem.read = [](void *ctx, u64 ea, u32 size) { return static_cast<core *>(ctx)->read(ea, size); };
        c.mem.write = [](void *ctx, u64 ea, u32 size, u64 value) { static_cast<core *>(ctx)->write(ea, size, value); };
        c.mem.fetch = [](void *ctx, u64 ea) { return static_cast<core *>(ctx)->fetch(ea); };
        c.mem.mapping_changed = [](void *ctx, const PPC::mapping_change &m) { static_cast<core *>(ctx)->mapping_changed(m); };
        c.mem.ctrl_written = [](void *ctx, PPC::core &who, u32 v) {
            auto *m = static_cast<core *>(ctx);
            const machine_guard guard(*m);
            m->ctrl_written(who, v);
        };
        c.mem.external_check = [](void *ctx, PPC::core &who) {
            auto *m = static_cast<core *>(ctx);
            const u32 t = who.regs.pir;
            // Free running (each thread's own decrementer), one pending since EE was clear: taken
            // now, after the instruction that set EE, not at the next chunk's start (a chunk of
            // native code ends only at a timer or a kick).
            // The hint cleared first, then the state looked at: a touch or a decrementer after this
            // sets it again (PPC::core::irq_hint).
            std::atomic_ref<u8>(who.irq_hint).store(0, std::memory_order_relaxed);
            std::atomic_thread_fence(std::memory_order_seq_cst);
            const bool dec = m->dec_local && std::atomic_ref<bool>(who.dec_pending).load(std::memory_order_acquire);
            const auto rehint = [&] {
                if (!m->iic_none[t] || std::atomic_ref<bool>(who.dec_pending).load(std::memory_order_acquire)) who.hint_interrupt();
            };
            // Nothing new at the controller for this thread since it found nothing there: nothing to do.
            if (!dec && m->iic_none[t] && m->iic.version[t].load(std::memory_order_acquire) == m->iic_seen[t]) {
                rehint();
                return;
            }
            // Else the controller asked (its own lock) and the thread's own registers changed: the
            // machine's lock is not needed (XBOX360_LOCK_EVERY_TURN=1: taken, as before).
            std::optional<machine_guard> guard;
            if (m->lock_every_turn) guard.emplace(*m);
            const u32 version = m->iic.version[t].load(std::memory_order_acquire);
            m->take_external(who, dec);
            m->iic_seen[t] = version;
            m->iic_none[t] = m->iic.deliverable(t) == IIC::VECTOR_NONE;
            rehint();
        };
        c.mem.asked_in_place = [](void *ctx, PPC::core &who) { return static_cast<core *>(ctx)->asked_in_place(who); };
        c.mem.store_conditional = [](void *ctx, PPC::core &who, u64 ea, u32 size, u64 expected, u64 value, bool &stored) {
            return static_cast<core *>(ctx)->store_conditional(who, ea, size, expected, value, stored);
        };
        c.mem.host_call = [](void *ctx, PPC::core &who, u32 n, u64 &cycles) { return static_cast<core *>(ctx)->run_host_call(who, n, cycles); };
        c.shared = &cores[t / 2];
        c.second_thread = t & 1;
        c.own_time = false;
    }
    for (auto &c : threads)
        c.mem.code_invalidated = [](void *ctx, u64 ea) {
            auto *m = static_cast<core *>(ctx);
            const translation t = m->translate(ea, access::read);
            if (t.what != translation::kind::ram) return;
            const u32 page = static_cast<u32>(t.physical >> 12);
            if (!m->ci.holds_code(page)) return;
            const machine_guard guard(*m);
            m->ci.invalidate_page(page, PPC::ci::engine::gone::ICBI);
        };
    for (u32 t = 0; t < THREADS; ++t) iic.hints[t] = &threads[t].irq_hint;
    setup_ci();
    XBOX360::USB::wire_controller_ports(*this);
    soc.fuses = &fuses;
    // A first-board Xenon's CPU: DD3 or older by libxenon's board table. Whether launch units read
    // 0x710200 (DD2) instead is not settled; CB 8192 only asks whether it is below 0x710700.
    for (auto &c : threads) c.pvr = PPC::XENON_DD3_PVR;
    threads[0].stop("not powered on");
}

void core::describe_io() {
    if (io_described) return;
    io_described = true;
    pios.chassis.init(HID_CHASSIS, true, true, true, true);
    auto &power = pios.chassis.chassis.digital_buttons.emplace_back();
    std::snprintf(power.name, sizeof power.name, "Power");
    power.common_id = DBCID_ch_power;
    power.state = 1;
    auto &reset_button = pios.chassis.chassis.digital_buttons.emplace_back();
    std::snprintf(reset_button.name, sizeof reset_button.name, "Reset");
    reset_button.common_id = DBCID_ch_reset;
    // The hard disk: a raw image of the drive (xbox360_hdd.cpp).
    pios.hard_disk.init(HID_DISC_DRIVE, true, true, true, false);
    pios.hard_disk.disc_drive.mechanism = DDM_generic_attach;
    pios.hard_disk.disc_drive.insert_disc = [](jsm_system *system, physical_io_device &device, multi_file_set &files) {
        auto &machine = *static_cast<core *>(system);
        // A QCOW2 image the frontend opened (its reader), else a raw image mapped here.
        if (files.disc_rd.read_bytes)
            device.disc_drive.media_present =
                machine.attach_hard_disk_reader(files.disc_rd, files.disc_source, files.files.empty() ? "QCOW2" : files.files.front().name);
        else device.disc_drive.media_present = !files.files.empty() && machine.attach_hard_disk(files.files.front());
    };
    pios.hard_disk.disc_drive.remove_disc = [](jsm_system *system) {
        auto &machine = *static_cast<core *>(system);
        machine.detach_hard_disk();
        machine.pios.hard_disk.disc_drive.media_present = false;
    };
    // The DVD drive: a disc in it from power-on (xbox360_dvd.cpp). Its tray is not modelled yet.
    pios.optical_drive.init(HID_DISC_DRIVE, true, true, true, false);
    pios.optical_drive.disc_drive.mechanism = DDM_generic_attach;
    pios.optical_drive.disc_drive.insert_disc = [](jsm_system *system, physical_io_device &device, multi_file_set &files) {
        auto &machine = *static_cast<core *>(system);
        device.disc_drive.media_present = !files.files.empty() && machine.insert_disc(files.files.front());
    };
    pios.optical_drive.disc_drive.remove_disc = [](jsm_system *system) {
        auto &machine = *static_cast<core *>(system);
        machine.eject_disc();
        machine.pios.optical_drive.disc_drive.media_present = false;
    };
    // The analogue outputs: the first audio engine's frames, 48 kHz 16-bit stereo (audio_frame).
    pios.audio.init(HID_AUDIO_CHANNEL, true, true, false, true);
    pios.audio.audio_channel.sample_rate = 48000;
    pios.audio.audio_channel.left = pios.audio.audio_channel.right = 1;
    pios.audio.audio_channel.num = 2;
    pios.display.init(HID_DISPLAY, true, true, false, true);
    auto &display = pios.display.display;
    display.kind = jsm::CRT;
    display.enabled = true;
    display.fps = 3.2e9 * GPU::core::NTSC_FRAME_DEN / GPU::core::NTSC_FRAME_NUM; // the mode's, from finish_frame on
    display.cur_output_width = display.pixelometry.cols.visible = FIRST_WIDTH;
    display.cur_output_height = display.pixelometry.rows.visible = FIRST_HEIGHT;
    display.pixelometry.cols.max_visible = MAX_PICTURE_WIDTH;
    display.pixelometry.rows.max_visible = MAX_PICTURE_HEIGHT;
    display.pixelometry.outbuf_info = {MAX_PICTURE_WIDTH, MAX_PICTURE_HEIGHT};
    display.geometry.physical_aspect_ratio = {16, 9};
    display.cur_output_bpp = 32;
    for (u32 i = 0; i < 2; ++i) {
        display.allocate_output(i, static_cast<size_t>(MAX_PICTURE_WIDTH) * MAX_PICTURE_HEIGHT * 4);
        std::fill_n(static_cast<u32 *>(display.output[i]), static_cast<size_t>(MAX_PICTURE_WIDTH) * MAX_PICTURE_HEIGHT,
                    0xff000000u);
    }
}
