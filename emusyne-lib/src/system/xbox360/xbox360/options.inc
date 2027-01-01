// The settings options, applied at power-on (core::reset) and when changed before the first frame.
void core::option_changed(const char *key, i32 value) {
    if (!std::strcmp(key, "xbox360_timing")) {
        if (timing_forced) return;
        const bool wanted = value == 1;
        if (wanted != real_time) {
            if (!wanted) free_stop();
            real_time = wanted;
            if (real_time) real_time_start();
            std::fprintf(stderr, "[xbox360] timing now %s (frame %llu)\n", real_time ? "real time" : "fixed",
                         static_cast<unsigned long long>(frames));
        }
        return;
    }
    if (!std::strcmp(key, "xbox360_refresh")) {
        refresh_choice = value;
        apply_refresh();
        return;
    }
    if (!std::strcmp(key, "xbox360_drive_timing")) {
        if (value >= 0 && value <= 2) drive_timing_option = value;
        apply_drive_timing();
        return;
    }
    if (!std::strcmp(key, "xbox360_unready_draws")) {
        if (value >= 0 && value <= 1) xenos_gpu.cp.leave_out_unready.store(value == 1, std::memory_order_relaxed);
        return;
    }
    if (!std::strcmp(key, "xbox360_poll_park")) {
        if (value >= 0 && value <= 1) poll_park_option = value;
        apply_poll_park();
        return;
    }
    static constexpr struct { const char *key; i32 console_settings::*field; i32 last; } settings[] = {
        {"xbox360_settings", &console_settings::apply, 1},
        {"xbox360_language", &console_settings::language, 10},
        {"xbox360_time_zone", &console_settings::time_zone, 1},
        {"xbox360_video", &console_settings::video, 2},
        {"xbox360_sign_in", &console_settings::sign_in, 1},
        {"xbox360_start_up", &console_settings::start_up, 2}};
    for (const auto &setting : settings)
        if (!std::strcmp(key, setting.key) && value >= 0 && value <= setting.last) {
            console_options.*setting.field = value;
            if (!frames && firmware_ready) apply_console_options();
        }
}

// The poll park on or off (its option, and what this machine allows). On: the store-conditional wake
// wired, before any code is built where it is on from the start (code built while it was off has no wake
// call: its parks end at their word's look, every poll_check, until the machine starts again). Off: no
// thread parks from then on; native code's wake calls stay, inert (nothing parked).
void core::apply_poll_park() {
    const bool was = poll_park;
    poll_park = poll_park_allowed && poll_park_option;
    if (poll_park && PPC::store_wake_ctx != this) {
        PPC::store_wake_ctx = this;
        PPC::store_wake = [](void *self, u64 ea) { static_cast<core *>(self)->poll_store_wake(ea); };
        PPC::store_wake_mask = &poll_parked;
    } else if (!poll_park && !frames && PPC::store_wake_ctx == this) {
        // Off before the machine runs: no wake calls built at all (a test of the machine without them).
        PPC::store_wake_mask = nullptr;
        PPC::store_wake_ctx = nullptr;
    }
    if (was != poll_park && frames) std::fprintf(stderr, "[xbox360] poll park %s\n", poll_park ? "on" : "off");
}

void core::apply_drive_timing() {
    const i32 was = drive_timing_mode;
    drive_timing_mode = title_drive_timing >= 0 ? title_drive_timing : drive_timing_option;
    static const char *const names[3] = {"instant", "fast", "realistic"};
    if (drive_timing_mode != was)
        std::fprintf(stderr, "[xbox360] DVD timing %s%s\n", names[drive_timing_mode], title_drive_timing >= 0 ? " (the title's)" : "");
}

// The display's rate ("xbox360_refresh"): 0 the programmed mode's (NTSC's 60000/1001 Hz, PAL's 50),
// 1 59.94 Hz (60000/1001), 2 60 Hz, 3 50 Hz, in frame lengths of 3.2 GHz cycles; set at once, the
// display's frames restarted there. XBOX360_REFRESH (Hz, a decimal or a fraction such as 60000/1001)
// sets any rate in its place.
void core::apply_refresh() {
    u64 num = 0, den = 0;
    switch (refresh_choice) {
    case 1: num = GPU::core::NTSC_FRAME_NUM, den = GPU::core::NTSC_FRAME_DEN; break;
    case 2: num = 160'000'000, den = 3; break;
    case 3: num = GPU::core::PAL_FRAME_NUM, den = GPU::core::PAL_FRAME_DEN; break;
    default: break;
    }
    if (const char *env = test_env("XBOX360_REFRESH")) {
        // Hz as a fraction a/b (b 1 for a decimal, its digits after the point as a power of ten):
        // a frame of 3.2e9 * b / a cycles, reduced.
        char *end{};
        u64 a = std::strtoull(env, &end, 10), b = 1;
        if (*end == '/') b = std::strtoull(end + 1, &end, 10);
        else if (*end == '.')
            for (const char *d = end + 1; *d >= '0' && *d <= '9' && b < 1'000'000; ++d) a = a * 10 + static_cast<u64>(*d - '0'), b *= 10;
        if (a && b && a <= 1000 * b) {
            num = 3'200'000'000ull * b;
            den = a;
            const u64 g = std::gcd(num, den);
            num /= g, den /= g;
            while (den >= 65536) num = (num + 1) / 2, den /= 2; // too fine a fraction: near enough
            std::fprintf(stderr, "[xbox360] XBOX360_REFRESH=%s: a frame of %llu/%llu cycles, %.6f Hz\n", env,
                         static_cast<unsigned long long>(num), static_cast<unsigned long long>(den), 3.2e9 * den / num);
        } else {
            std::fprintf(stderr, "[xbox360] XBOX360_REFRESH=%s: not a rate in Hz (a number up to 1000, or a fraction a/b): ignored\n", env);
        }
    }
    xenos_gpu.set_rate(num, den);
}

// The options' settings written into the flash's MobileB.dat (xbox360_settings.cpp), where the
// kernel reads them, with the dashboard's first-run setup marked done.
void core::apply_console_options() {
    // The cable: component (HD) or composite (libxenon's codes 0Ch and 57h; the kernel's type in
    // bits 2-4), whatever the settings choice.
    smc.av_pack = console_options.video == 0 ? 0x0c : 0x57;
    host_time_zone zone{};
    std::time_t now = std::time(nullptr);
    std::tm local{};
#if defined(_WIN32)
    localtime_s(&local, &now);
#else
    localtime_r(&now, &local);
#endif
    const bool zone_known = query_host_time_zone(local.tm_year + 1900, zone);
    char language[3]{};
    const bool language_known = query_host_language(language);
    console_options.profile = console_options.sign_in == 1 ? drive_profile() : 0;
    char why[200];
    if (!apply_console_settings(nand_physical, nand, console_options, zone_known ? &zone : nullptr,
                                language_known ? language : nullptr, why, sizeof why) &&
        why[0])
        std::fprintf(stderr, "[xbox360] settings not written: %s\n", why);
}
