bool core::request_capture(const char *path, u32 frames, bool pictures) {
    if (capture_asked.load(std::memory_order_acquire) || capture_running.load(std::memory_order_acquire) || !frames) return false;
    std::snprintf(capture_path, sizeof capture_path, "%s", path);
    capture_frames = frames;
    capture_pictures = pictures;
    capture_flip.store(0, std::memory_order_relaxed);
    capture_running.store(true, std::memory_order_relaxed);
    capture_asked.store(true, std::memory_order_release);
    return true;
}

bool core::draw(u32 initiator, u32 dma_base, u32 dma_size, char *why, size_t why_size) {
    const u64 now = frame.load(std::memory_order_relaxed);
    const auto finished = [&](bool failed, const char *result) {
        std::snprintf(capture_result, sizeof capture_result, "%s", result);
        capture_failed.store(failed, std::memory_order_relaxed);
        capture_running.store(false, std::memory_order_relaxed);
        capture_finished.fetch_add(1, std::memory_order_release);
    };
    // XBOX360_CAPTURE_EVERY=every,frames[,offset] (a test aid): a frontend's capture of `frames` frames asked for at
    // `offset` into every `every` frames, as the headless runner asks for its last pictures' (kc_<frame>.x3d in the
    // working folder): what a capture does to the pictures round it, many times in one run.
    // A fourth number, 1: the game's own pictures, as the frontend asks for them.
    static const std::array<u64, 4> capture_test = [] {
        std::array<u64, 4> v{};
        if (const char *e = test_env("XBOX360_CAPTURE_EVERY")) {
            char *end{};
            v[0] = std::strtoull(e, &end, 10);
            for (size_t i = 1; i < v.size() && *end == ','; ++i) v[i] = std::strtoull(end + 1, &end, 10);
        }
        return v;
    }();
    // XBOX360_CP_STALL=every,ms[,offset] (a test aid): the command processor asleep `ms` milliseconds at its first draw of
    // the frame `offset` into every `every` frames, with nothing else changed: a halt in the middle of a picture, as a
    // draw waiting for its pipeline makes, to see what the pictures after it show.
    static const std::array<u64, 3> stall_test = [] {
        std::array<u64, 3> v{};
        if (const char *e = test_env("XBOX360_CP_STALL")) {
            char *end{};
            v[0] = std::strtoull(e, &end, 10);
            if (*end == ',') v[1] = std::strtoull(end + 1, &end, 10);
            if (*end == ',') v[2] = std::strtoull(end + 1, &end, 10);
        }
        return v;
    }();
    static u64 stall_test_last = ~0ull;
    if (stall_test[0] && stall_test[1] && now >= stall_test[0] && now % stall_test[0] == stall_test[2] % stall_test[0] && now != stall_test_last) {
        stall_test_last = now;
        std::this_thread::sleep_for(std::chrono::milliseconds(stall_test[1]));
        std::fprintf(stderr, "[xenos CP] frame %llu: asleep %llu ms (XBOX360_CP_STALL)\n", static_cast<unsigned long long>(now),
                     static_cast<unsigned long long>(stall_test[1]));
    }
    static u64 capture_test_last = ~0ull;
    if (capture_test[0] && capture_test[1] && now >= capture_test[0] && now % capture_test[0] == capture_test[2] % capture_test[0] &&
        now != capture_test_last && !dumper) {
        capture_test_last = now;
        char path[64];
        std::snprintf(path, sizeof path, "kc_%llu.x3d", static_cast<unsigned long long>(now));
        request_capture(path, static_cast<u32>(capture_test[1]), capture_test[3] != 0);
    }
    // A frontend's capture asked for: a dump from the next frame (any dump running ends first).
    if (capture_asked.exchange(false, std::memory_order_acquire)) {
        dumper.reset();
        auto d = std::make_unique<dump_writer>();
        std::string error;
        d->pictures = capture_pictures ? capture_frames : 0;
        if (d->open(std::string(capture_path), now + 1, capture_pictures ? 0 : capture_frames, std::string{}, REG::REGISTER_COUNT, error)) {
            if (capture_pictures)
                std::fprintf(stderr, "[xenos dump] capturing %u of the game's pictures from frame %llu to %s\n", capture_frames,
                             static_cast<unsigned long long>(now + 1), capture_path);
            else
                std::fprintf(stderr, "[xenos dump] capturing frames %llu-%llu to %s\n", static_cast<unsigned long long>(now + 1),
                             static_cast<unsigned long long>(now + capture_frames), capture_path);
            dumper = std::move(d);
            dumper->frontend = true;
            dumper->waiting = capture_pictures, dumper->waiting_from = now;
        } else {
            finished(true, error.c_str());
        }
    }
    // A frontend's capture past 4 GB: stopped, whatever its frames (a capture never fills the disk).
    if (dumper && dumper->frontend && dumper->bytes() > (4ull << 30)) {
        std::fprintf(stderr, "[xenos dump] %s: over 4 GB, stopped (%llu events)\n", dumper->path.c_str(),
                     static_cast<unsigned long long>(dumper->events));
        dumper.reset();
        finished(true, "the capture grew past 4 GB and was stopped");
    }
    const u64 shown = pictures_shown.load(std::memory_order_relaxed);
    if (dumper && (dumper->over(now) || dumper->pictures_over(now, shown))) {
        // Its frames dumped: closed (a frontend's capture told it is done).
        std::fprintf(stderr, "[xenos dump] %s: %llu events; %llu of %llu reads changed between the capture's read and the packet's end (dumped as read)\n",
                     dumper->path.c_str(), static_cast<unsigned long long>(dumper->events), static_cast<unsigned long long>(dumper->reads_changed),
                     static_cast<unsigned long long>(dumper->reads_total));
        if (dumper->frontend) finished(false, dumper->path.c_str());
        dumper.reset();
    }
    // XBOX360_KEEP_PAUSE=every,frames[,offset] (a test aid): keeping paused for `frames` frames of every `every`, from
    // `offset` into each, as a dump's start pauses it (every kept resolve put into RAM, the resolves after it read back)
    // but with no dump: to see what a capture's beginning does to the pictures after it, many times in one run.
    static const std::array<u64, 3> pause_test = [] {
        std::array<u64, 3> v{};
        if (const char *e = test_env("XBOX360_KEEP_PAUSE")) {
            char *end{};
            v[0] = std::strtoull(e, &end, 10);
            if (*end == ',') v[1] = std::strtoull(end + 1, &end, 10);
            if (*end == ',') v[2] = std::strtoull(end + 1, &end, 10);
        }
        return v;
    }();
    const bool test_pause = pause_test[0] && now >= pause_test[0] && (now + pause_test[0] - pause_test[2] % pause_test[0]) % pause_test[0] < pause_test[1];
    // A dump running: nothing kept on the GPU (its replay reads RAM as the dump has it), the kept
    // resolves put into RAM as it begins.
    if (const bool paused = (dumper && dumper->wanted(now)) || test_pause; keep_resolves && paused != keep_paused) {
        keep_paused = paused;
        if (test_pause && keep_paused) std::fprintf(stderr, "[xenos CP] frame %llu: keeping paused (XBOX360_KEEP_PAUSE)\n", static_cast<unsigned long long>(now));
        if (keep_paused && !release_kept(0, ~0u, why, why_size, 1)) return false;
    }
    const auto picture_ended = [&] {
        return last_resolve.second && dumper->ends.resolved({file[CTX::RB_COPY_DEST_BASE] & 0x1ffff000u, last_resolve.second, file[CTX::RB_COPY_CONTROL] & 7});
    };
    if (dumper && dumper->waiting) {
        // Until a picture of the game's ends: the capture's first packet is the next one's first.
        const u64 count = flips.load(std::memory_order_acquire);
        dumper->ends.flipped(count, front_address.load(std::memory_order_relaxed), front_bytes.load(std::memory_order_relaxed));
        last_resolve = {};
        const bool ran = draw_packet(initiator, dma_base, dma_size, why, why_size);
        const bool ended = picture_ended();
        if (ended || now >= dumper->waiting_from + dump_writer::LEARN_WAIT) {
            dumper->waiting = false;
            // (The picture just ended has its flip before the first captured one's.)
            capture_flip.store(count + (ended ? 2 : 1), std::memory_order_release);
            if (!ended) std::fprintf(stderr, "[xenos dump] %s: where the game's pictures end is not known: it begins within one\n", dumper->path.c_str());
        }
        return ran;
    }
    if (!dumper || !dumper->wanted(now)) return draw_packet(initiator, dma_base, dma_size, why, why_size);
    if (!dumper->seeded) {
        // EDRAM as the dump begins, for its replay (edram_seeds): all before it drawn and its
        // resolves in RAM, then the renderer's targets written beside the dump.
        dumper->seeded = true;
        dumper->shown_from = dumper->shown_last = shown, dumper->frame_from = now;
        dump_written.clear();
        // XBOX360_TARGET_DUMP_AT_DUMP=1: the target dumps' draws counted from the dump's first, as its replay counts
        // them: the live run's targets and the replay's at the same draws, to compare.
        if (test_env("XBOX360_TARGET_DUMP_AT_DUMP")) {
            dump_draws_from(captured_draws());
            std::fprintf(stderr, "[xenos dump] target dumps' draws counted from live draw %ld\n", captured_draws());
        }
        dumper->base_serial = resolve_serial;
        if (renderer.snapshot) {
            if (!finish_commands(why, why_size)) return false;
            // XBOX360_DUMP_RAM=1: RAM as it begins too (DUMP_RAM), everything before it drawn and resolved into it (a few
            // hundred MB). Without it a replay starts from zeros and the bytes each event read: what it reads besides
            // those it reports (xenos-replay's protected RAM), each a read the capture should note.
            static const bool dump_ram = test_env("XBOX360_DUMP_RAM") && test_env("XBOX360_DUMP_RAM")[0] == '1';
            if (dump_ram) dumper->seed_ram(port.ram, port.ram_size);
            char failed[256] = {};
            const std::string seeds = dumper->path + ".seeds";
            // XBOX360_DUMP_SEEDS=0[,n] (a test aid): no snapshot taken (the dump's replay starts from an empty EDRAM), and
            // with n the command processor asleep n ms in its place: the snapshot's halt without its copies.
            static const bool no_seeds = test_env("XBOX360_DUMP_SEEDS") && test_env("XBOX360_DUMP_SEEDS")[0] == '0';
            static const long seeds_sleep_ms = [] {
                const char *e = test_env("XBOX360_DUMP_SEEDS");
                const char *c = e ? std::strchr(e, ',') : nullptr;
                return c ? std::atol(c + 1) : 0l;
            }();
            const auto snapshot_from = std::chrono::steady_clock::now();
            const auto snapshot_ms = [&] { return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - snapshot_from).count(); };
            if (no_seeds) {
                if (seeds_sleep_ms > 0) std::this_thread::sleep_for(std::chrono::milliseconds(seeds_sleep_ms));
                std::fprintf(stderr, "[xenos dump] no seeds taken for %s (XBOX360_DUMP_SEEDS=0; %.1f ms asleep in their place)\n", dumper->path.c_str(), snapshot_ms());
            } else if (renderer.snapshot(renderer.context, seeds.c_str(), failed, sizeof failed))
                std::fprintf(stderr, "[xenos dump] EDRAM as the dump begins: %s (the snapshot took %.1f ms)\n", seeds.c_str(), snapshot_ms());
            else
                std::fprintf(stderr, "[xenos dump] no seeds for %s: %s\n", dumper->path.c_str(), failed);
        } else {
            report_unmodelled("xenos dump", "a dump's seeds (EDRAM as it begins): the renderer takes no snapshot; its replay starts from zeros");
        }
    }
    // Dumped (xenos_dump.h): its inputs, then what it read once it has run.
    const auto words = [&](u32 n) { return loaded[n] ? std::span<const u32>(loaded[n]->words) : std::span<const u32>(); };
    dumper->set_ram(port.ram, port.ram_size);
    dumper->begin(now, file.data(), words(0), words(1), initiator, dma_base, dma_size, front_address.load(std::memory_order_relaxed));
    // The destinations still pending as it begins (their bytes not RAM's yet): not dumped as RAM holds them.
    // XBOX360_DUMP_OWNED=0: dumped (as before 2026-12-14).
    static const bool leave_owned = [] {
        const char *v = test_env("XBOX360_DUMP_OWNED");
        return !v || v[0] != '0';
    }();
    std::vector<std::pair<u32, u32>> owned;
    auto &log = jsm::g_ram_write_log;
    if (renderer.retired_serial) {
        const u64 retired = renderer.retired_serial(renderer.context);
        // (Those it finds retired, dropped first as draw_packet would: the count the packet's capture sees.)
        u32 live = 0;
        for (const auto &p : pending) live += !(p.serial && p.serial <= retired && !p.kept);
        dumper->note_retired(retired > dumper->base_serial ? retired - dumper->base_serial : 0, live);
    }
    if (leave_owned) {
        // Those the renderer has put in RAM since are pending no more (as draw_packet finds next, here first): their
        // bytes are RAM's, dumped. Without this a dump's first packet left out all that finish_commands had just settled.
        if (!pending.empty() && renderer.retired_serial) {
            const u64 retired = renderer.retired_serial(renderer.context);
            pending.erase_if([&](const pending_surface &p) { return p.serial && p.serial <= retired && !p.kept; });
            retired_seen = std::max(retired_seen, retired);
            constants_landed(retired);
        }
        for (const auto &p : pending)
            if (p.end > p.begin) owned.emplace_back(p.begin, static_cast<u32>(std::min<u64>(p.end - p.begin, 0xffffffffu)));
        // And those the dump's resolves wrote that the CPU has not written since (the RAM write log's word): the
        // replay's resolves make them. Without the log, dumped as RAM holds them.
        // Each stamped once it is pending no more (its bytes put into RAM by the renderer, which the log counts as a
        // write): from then on, the CPU's writes alone.
        if (log.active() && !textures.session_open) log.begin_session(), textures.session_open = true;
        for (auto &d : dump_written)
            if (!d.stamp && std::none_of(pending.begin(), pending.end(), [&](const pending_surface &p) {
                    return u64{p.begin} < u64{d.begin} + d.bytes && u64{d.begin} < p.end;
                }))
                d.stamp = coherence::source_check::log_watch(port.ram, port.ram_size, d.begin, d.bytes), d.stamped = true;
        std::erase_if(dump_written, [&](const dump_resolved &d) {
            return !log.in_session() || (d.stamped && (!d.stamp || !log.unwritten(port.ram + d.begin, d.bytes, d.stamp)));
        });
        for (const auto &d : dump_written) owned.emplace_back(d.begin, d.bytes);
    }
    last_resolve = {};
    const bool ran = draw_packet(initiator, dma_base, dma_size, why, why_size);
    if (dumper->pictures && picture_ended()) dumper->note_picture(++dumper->pictures_done);
    dumper->finish(port.ram, port.ram_size, ran, why, owned);
    if (dumper->pictures && dumper->pictures_done >= dumper->pictures) {
        std::fprintf(stderr, "[xenos dump] %s: %u pictures, %llu events\n", dumper->path.c_str(), dumper->pictures_done,
                     static_cast<unsigned long long>(dumper->events));
        if (dumper->frontend) finished(false, dumper->path.c_str());
        dumper.reset();
        return ran;
    }
    if (leave_owned && last_resolve.second && u64{last_resolve.first} + last_resolve.second <= port.ram_size && log.active())
        dump_written.push_back({last_resolve.first, last_resolve.second, 0, false});
    return ran;
}
