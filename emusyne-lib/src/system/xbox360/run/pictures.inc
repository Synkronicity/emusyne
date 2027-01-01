bool core::pictures_at_flip() const {
    static const bool off = (test_env("XBOX360_FLIP_PICTURES") && test_env("XBOX360_FLIP_PICTURES")[0] == '0') ||
                            test_env("XBOX360_CPU_SCAN_OUT") || test_env("XBOX360_NO_SCAN_OUT");
    const auto &r = xenos_gpu.cp.renderer;
    return !off && real_time && r.present && r.show && free_running.load(std::memory_order_acquire);
}

// The scan-out of a surface as the renderer composes it. False where there is none, or of a depth not drawn.
bool core::picture_request(const GPU::core::surface &s, XENOS::present_request &r) const {
    if (!s.width || !s.height || !s.pitch || (s.control & 3) != 2) return false;
    u32 w = s.out_width, h = s.out_height;
    if (w < 320 || h < 240) w = s.width, h = s.height;
    w = std::min(w, MAX_PICTURE_WIDTH), h = std::min(h, MAX_PICTURE_HEIGHT);
    r.frame = frames;
    r.address = s.address & (RAM_SIZE - 1);
    r.pitch = s.pitch;
    r.x = s.x, r.y = s.y, r.width = s.width, r.height = s.height;
    r.view_x = s.view_x, r.view_y = s.view_y;
    r.in_ram = !kept_any(r.address, static_cast<u32>(std::min<u64>(u64{(s.pitch + 31) & ~31u} * ((s.y + s.height + 31) & ~31u) * 4, RAM_SIZE)));
    r.h_ratio = r.v_ratio = 0;
    if (s.scaled && s.h_ratio && s.v_ratio) r.h_ratio = static_cast<float>(s.h_ratio / 16777216.0), r.v_ratio = static_cast<float>(s.v_ratio / 16777216.0);
    r.out_width = w, r.out_height = h;
    // The picture: the active area less the borders (none where they leave no picture); black round it.
    r.pic_x = r.pic_y = 0, r.pic_w = w, r.pic_h = h;
    if (s.border_left + s.border_right < w && s.border_top + s.border_bottom < h) {
        r.pic_x = s.border_left, r.pic_y = s.border_top;
        r.pic_w = w - s.border_left - s.border_right, r.pic_h = h - s.border_top - s.border_bottom;
    }
    r.format = ((s.control >> 8) & 7) == 1 ? 1u : 0u;
    xenos_gpu.lut_copy(r.lut);
    return true;
}

// Whether its picture is still what the surface holds: every page the renderer's copy's, none written since.
bool core::swap_current(const swap_surface &s) const {
    if (!s.ticket || !s.bytes || u64{s.address} + s.bytes > RAM_SIZE) return false;
    for (u32 page = s.address >> 12; page <= (s.address + s.bytes - 1) >> 12; ++page)
        if (!((kept_bits[page >> 6].load(std::memory_order_acquire) >> (page & 63)) & 1) || kept_serials[page].load(std::memory_order_relaxed) > s.serial)
            return false;
    return true;
}

void core::flipped(XENOS::present_request &r, bool by_guest) {
    const u64 now = rt_machine_at(host_clock.counter());
    const u64 at = static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
    flip_at.store(at, std::memory_order_relaxed);
    r.flips = flips.fetch_add(1, std::memory_order_acq_rel) + 1;
    xenos_gpu.cp.flips.store(r.flips, std::memory_order_release);
    r.flip_at = at;
    flip_catcher::field f{now, now, now};
    const bool shown = xenos_gpu.field_at(now, f);
    const u64 soft = f.start;
    u64 due = std::max(soft, now);
    static const bool by_field = !(test_env("XBOX360_FLIP_CATCHER") && test_env("XBOX360_FLIP_CATCHER")[0] == '0');
    if (by_field && shown && pictures_at_flip()) {
        // The vertical blank's handler: a guest thread's flip inside an interrupt, or before that blank is acknowledged.
        const bool handler = by_guest && tls_cpu && (xenos_gpu.vblank_pending() || iic.blocks[tls_cpu->regs.pir].in_service_count);
        const std::lock_guard held(catcher_lock);
        const u64 buffer = catcher.buffer;
        due = catcher.flip(now, f, handler, display_follows.load(std::memory_order_relaxed));
        if (catcher.buffer > buffer)
            std::fprintf(stderr, "[xbox360 video] the game's flips come %.2f ms after scanout starts: its pictures are now due %.0f ms after it\n",
                         static_cast<double>(now - f.start) / flip_catcher::MILLISECOND, static_cast<double>(catcher.buffer) / flip_catcher::MILLISECOND);
        else if (catcher.buffer < buffer)
            std::fprintf(stderr, "[xbox360 video] the game's flips no longer come from its vertical blank's handler: pictures due as scanout starts again\n");
    }
    r.due = at + (due - now) * 5 / 16;
    if (soft < now) {
        flips_by[2].fetch_add(1, std::memory_order_relaxed);
        for (u64 was = flip_latest.load(std::memory_order_relaxed); now - soft > was && !flip_latest.compare_exchange_weak(was, now - soft, std::memory_order_relaxed);) {}
    } else flips_by[now - std::min<u64>(now, xenos_gpu.vblank_at) > 640'000].fetch_add(1, std::memory_order_relaxed);
}

// On the command processor's thread, a kept resolve recorded: true where it finishes the picture of one of the game's
// display buffers (its first and last rows both written since the last one composed: a picture made in tiles takes several).
bool core::swap_resolved(u32 begin, u32 end, u64 serial) {
    if (!pictures_at_flip()) {
        if (XENOS::present_request r{}; (begin & 0x1ffff000u) == xenos_gpu.cp.front_address.load(std::memory_order_relaxed)) flipped(r); // counted alone
        return false;
    }
    const std::lock_guard held(swaps_lock);
    for (auto &s : swaps) {
        if (!s.bytes || begin >= s.address + s.bytes || end <= s.address || u64{s.address} + s.bytes > RAM_SIZE) continue;
        const u32 first = s.address >> 12, last = s.tail >> 12;
        if (kept_serials[first].load(std::memory_order_relaxed) <= s.serial || kept_serials[last].load(std::memory_order_relaxed) <= s.serial) continue;
        GPU::core::surface out{};
        if (!xenos_gpu.scanout(out)) return false;
        const u32 front = out.address & (RAM_SIZE - 1);
        out.address = s.address;
        if (!picture_request(out, s.r)) return false;
        s.serial = serial;
        s.ticket = ++tickets;
        swap_next = s.r;
        swap_next.ticket = s.ticket;
        swap_next.hold = front != s.address;
        return true;
    }
    return false;
}

void core::swap_compose() {
    // Into the surface shown: that is the flip.
    if (!swap_next.hold) flipped(swap_next), note_flip(swap_next.address, true, true), shown_held.fetch_add(1, std::memory_order_relaxed);
    const auto &r = xenos_gpu.cp.renderer;
    if (r.present(r.context, swap_next) != XENOS::present_result::queued) {
        const std::lock_guard held(swaps_lock);
        for (auto &s : swaps)
            if (s.ticket == swap_next.ticket) s.ticket = 0;
    }
}

// The primary surface's address written (by a guest thread, its vertical blank's handler, or by the command processor), or
// (`resolve`) a resolve into the surface shown, counted already. No wait here for the GPU, its lock or the render worker.
void core::note_flip(u32 address, bool changed, bool resolve) {
    static const std::array<u64, 2> log = [] {
        unsigned long long from = 1, to = 0;
        if (const char *e = test_env("XBOX360_FLIP_LOG")) std::sscanf(e, "%llu,%llu", &from, &to);
        return std::array<u64, 2>{from, to};
    }();
    if (frames >= log[0] && frames <= log[1]) {
        const u64 now = rt_machine_at(host_clock.counter()), blank = xenos_gpu.vblank_at;
        std::fprintf(stderr, "[flip] frame %llu: %s %08x%s by %s%d, %.2f ms after the vertical blank\n", static_cast<unsigned long long>(frames),
                     resolve ? "a resolve into the surface shown" : "surface", address, changed || resolve ? "" : " (the same)", tls_cpu ? "thread " : "the GPU ",
                     tls_cpu ? static_cast<int>(tls_cpu->regs.pir) : 0, (static_cast<double>(now) - static_cast<double>(blank)) / 3.2e6);
    }
    // The gap from the switch before, for rt_hitch (which looks at the display's frame ends alone).
    if ((changed || resolve) && real_time && hitch_ns) {
        const u64 at = host_clock.counter(), before = switch_at.exchange(at, std::memory_order_acq_rel);
        if (before && at > before)
            for (u64 had = switch_gap.load(std::memory_order_relaxed); had < at - before && !switch_gap.compare_exchange_weak(had, at - before, std::memory_order_relaxed);) {}
    }
    // XBOX360_FLIP_TIMES=1: each picture's flip by the host's counter (the vCPU sampler's clock, mach_absolute_time on macOS).
    static const bool flip_times = test_env("XBOX360_FLIP_TIMES") != nullptr;
    if (flip_times && (changed || resolve))
        std::fprintf(stderr, "[flip at] %llu frame %llu\n", static_cast<unsigned long long>(host_clock.counter()), static_cast<unsigned long long>(frames));
    if (resolve || !changed) return;
    xenos_gpu.cp.front_address.store(address & 0x1ffff000u, std::memory_order_relaxed);
    XENOS::present_request r{};
    flipped(r);
    if (!pictures_at_flip()) return;
    GPU::core::surface s{};
    if (!xenos_gpu.scanout(s) || !picture_request(s, r)) return;
    u64 ticket = 0;
    {
        const std::lock_guard held(swaps_lock);
        auto it = std::find_if(swaps.begin(), swaps.end(), [&](const swap_surface &k) { return k.bytes && k.address == r.address; });
        const u32 row = ((s.pitch + 31) & ~31u) * 32 * 4, rows = (s.y + s.height + 31) / 32;
        if (it == swaps.end()) {
            it = std::min_element(swaps.begin(), swaps.end(), [](const swap_surface &a, const swap_surface &b) { return a.used < b.used; });
            *it = {};
        }
        if (it->bytes != row * rows) it->ticket = 0;
        it->address = r.address, it->bytes = row * rows, it->tail = r.address + row * (rows - 1);
        it->used = ++swaps_used;
        if (it->r.same_picture(r) && swap_current(*it)) ticket = it->ticket;
        else it->ticket = 0;
    }
    const auto &port = xenos_gpu.cp.renderer;
    if (ticket && port.show(port.context, ticket, r.flips, r.flip_at, r.due, r.frame)) {
        shown_held.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    // Not composed, or not what the surface holds now: composed here, on a thread that may wait for room in the queue.
    shown_composed.fetch_add(1, std::memory_order_relaxed);
    submit_shared([this, r] { xenos_gpu.cp.renderer.present(xenos_gpu.cp.renderer.context, r); });
}

namespace {
// The picture: the scan-out's primary surface as its registers stand at the frame's end. Its pixels
// are 32 bits, B, G, R, A in memory, tiled in 32x32 blocks as the GPU's 2D textures are (libxenon's
// console writes its framebuffer so: console.c console_pset32, used as documentation; its layout is
// XENOS::tiled_offset_2d's). The picture is the CRTC's active area (the output mode: 640x480 in the
// 1888 kernel's boot mode), its pixels from the viewport into the surface's window, through the
// scaler where it is enabled (GPU::core::surface). Not modelled: the colour matrix and gamma, the
// overlay, and when in the frame a flip takes effect.
// One output pixel's source taps along an axis: the first source index and the weights (sum 1).
struct taps {
    u32 first{};
    std::vector<float> weight;
};

// The scaler along one axis: `out` pixels from `avail` source pixels, `ratio` source pixels per
// output pixel (2.24 fixed point). Centred, as the 1888 kernel's init values say: +0x65B8 and
// +0x65C8 are (ratio + taps + 1) / 2 in 16.16 for its 10 horizontal and 6 vertical taps
// (+0x6594 0x905: taps less one in bits 8-11 and 0-2), the centred phase for a filter of that many
// taps. Its own filter, the polyphase coefficients written through +0x6578/+0x657C, is not
// applied (their layout has no source): a tent as wide as a source pixel or the ratio, whichever
// is wider, stands in, so a reduction averages what it covers.
std::vector<taps> scale_axis(u32 out, u32 avail, u32 ratio) {
    std::vector<taps> t(out);
    const double r = ratio / 16777216.0, radius = std::max(1.0, r);
    for (u32 o = 0; o < out; ++o) {
        const double centre = (o + 0.5) * r - 0.5;
        const i64 lo = static_cast<i64>(std::floor(centre - radius)) + 1, hi = static_cast<i64>(std::floor(centre + radius));
        std::vector<float> w;
        double sum = 0;
        const i64 first = std::clamp<i64>(lo, 0, avail - 1);
        for (i64 i = lo; i <= hi; ++i) {
            const double weight = std::max(0.0, 1.0 - std::abs(static_cast<double>(i) - centre) / radius);
            const i64 at = std::clamp<i64>(i, 0, avail - 1) - first;
            if (at < 0) continue;
            if (static_cast<size_t>(at) >= w.size()) w.resize(static_cast<size_t>(at) + 1, 0.0f);
            w[static_cast<size_t>(at)] += static_cast<float>(weight);
            sum += weight;
        }
        if (sum > 0)
            for (auto &x : w) x = static_cast<float>(x / sum);
        t[o] = {static_cast<u32>(first), std::move(w)};
    }
    return t;
}
} // namespace

void core::scan_out() {
    auto &display = pios.display.display;
    u32 *out = static_cast<u32 *>(display.output[display.active_draw_buffer]);
    GPU::core::surface s{};
    // The scan-out's registers, which the threads write: under the GPU's lock. The picture is
    // drawn from RAM after it, unlocked (a frame the guest writes meanwhile may tear, as a real
    // scan-out of a buffer being drawn would).
    bool shown;
    {
        // (The registers are under the display's own lock; the GPU's is held through waits for the renderer.)
        std::optional<gpu_guard> guard;
        if (!pictures_at_flip()) guard.emplace(*this);
        picture_flips = flips.load(std::memory_order_acquire), picture_flip_at = flip_at.load(std::memory_order_relaxed);
        shown = ram && xenos_gpu.scanout(s) && s.width && s.height && s.pitch;
    }
    // The picture's size: the CRTC's active area once programmed (a mode of at least 320x240);
    // before that, the surface's window. A mode larger than the output buffer is cut.
    if (shown) {
        u32 w = s.out_width, h = s.out_height;
        if (w < 320 || h < 240) w = s.width, h = s.height;
        w = std::min(w, MAX_PICTURE_WIDTH);
        h = std::min(h, MAX_PICTURE_HEIGHT);
        if (w != display.cur_output_width || h != display.cur_output_height) {
            display.set_visible_area(w, h);
            display.cur_output_width = w;
            display.cur_output_height = h;
            std::fprintf(stderr, "[xbox360] picture now %ux%u (frame %llu)\n", w, h, static_cast<unsigned long long>(frames));
        }
    }
    const u32 out_w = display.cur_output_width, out_h = display.cur_output_height;
    if (shown) {
        xenos_gpu.cp.front_address.store(s.address & 0x1ffff000u, std::memory_order_relaxed);
        xenos_gpu.cp.front_bytes.store(((s.pitch + 31) & ~31u) * ((s.y + s.height + 31) & ~31u) * 4, std::memory_order_relaxed);
        // A new picture: a flip, or a resolve into the buffer on screen (a game that does not flip);
        // one a scan-out however it came. Its machine time since the last: the scan-outs between, each
        // the display's period (cycles at 3.2 GHz).
        bool fresh = false;
        if (s.address != perf_scan_address) {
            perf_scan_address = s.address;
            perf_flips.fetch_add(1, std::memory_order_relaxed);
            fresh = true;
        }
        if (const u64 r = xenos_gpu.cp.front_resolves.load(std::memory_order_relaxed); r != shown_front_resolves) {
            shown_front_resolves = r;
            fresh = true;
        }
        if (fresh) {
            const u64 period = xenos_gpu.frame_period.load(std::memory_order_relaxed);
            const double cycles = static_cast<double>(period >> 16) / static_cast<double>(std::max<u64>(period & 0xffff, 1));
            // The first picture only starts the count (no time before it).
            if (shown_started) {
                const u64 seq = shown_seq.load(std::memory_order_relaxed);
                const float ms = static_cast<float>(static_cast<double>(frames - shown_at_frame) * cycles / 3.2e6);
                shown_ms[seq % perf_report::FRAME_RING].store(std::bit_cast<u32>(ms), std::memory_order_relaxed);
                shown_seq.store(seq + 1, std::memory_order_release);
                xenos_gpu.cp.pictures_shown.store(seq + 1, std::memory_order_relaxed);
            }
            shown_started = true;
            shown_at_frame = frames;
        }
    }
    // A test: no picture drawn (the frame counts above kept).
    static const bool no_picture = test_env("XBOX360_NO_SCAN_OUT") != nullptr;
    if (no_picture) return;
    for (u32 y = 0; y < out_h; ++y) std::fill_n(out + static_cast<size_t>(y) * MAX_PICTURE_WIDTH, out_w, 0xff000000u);
    if (!shown) return;
    if ((s.control & 3) != 2) {
        report_unmodelled("xbox360 Xenos GPU", "the scan-out's surface depth (D1GRPH_CONTROL bits 0-1) not 32 bits: not drawn", s.control);
        return;
    }
    // The surface's 32-bit format (D1GRPH_CONTROL bits 8-10; AVIVO's numbering, the Radeon register
    // documentation's): 0 ARGB8888, 1 ARGB2101010 (Halo 3's front buffer, control 0x102). Its 10-bit
    // channels through the 8-bit-indexed lookup table, between neighbouring entries by their low two
    // bits (inferred). The others drawn as ARGB8888, reported.
    const u32 scan_format = (s.control >> 8) & 7;
    if (scan_format == 1)
        report_unmodelled("xbox360 Xenos GPU", "an ARGB2101010 scan-out: each 10-bit channel through the lookup table between its "
                                               "neighbouring 8-bit entries (inferred)");
    else if (scan_format)
        report_unmodelled("xbox360 Xenos GPU", "a scan-out surface format other than ARGB8888 and ARGB2101010 (D1GRPH_CONTROL bits 8-10): "
                                               "drawn as ARGB8888", scan_format);
    report_unmodelled("xbox360 Xenos GPU",
                      "the scan-out: the primary surface (+0x6110) drawn at each frame's end, 32 bits a pixel, tiled (libxenon's layout), "
                      "through the viewport and the scaler (a tent filter, not its own coefficients), inside black borders (+0x6044-0x6050: "
                      "inferred, their colour not modelled); no colour matrix, gamma or overlay");
    if (s.border_top != s.border_bottom || s.border_left || s.border_right)
        report_unmodelled("xbox360 Xenos GPU", "scan-out borders other than equal above and below (+0x6044, +0x6048): which is the top, and +0x604C/+0x6050 "
                          "as left and right, are guesses", s.border_left | s.border_right << 16);
    // Printed where the surface's shape changes, or its address is neither of the last two shown (a
    // double buffer's flips are not).
    if ((s.address != shown_surface.address && s.address != flipped_from) || s.pitch != shown_surface.pitch || s.width != shown_surface.width ||
        s.height != shown_surface.height || s.x != shown_surface.x || s.y != shown_surface.y || s.view_x != shown_surface.view_x ||
        s.view_y != shown_surface.view_y || s.scaled != shown_surface.scaled || s.h_ratio != shown_surface.h_ratio ||
        s.v_ratio != shown_surface.v_ratio || s.out_width != shown_surface.out_width || s.out_height != shown_surface.out_height ||
        s.border_left != shown_surface.border_left || s.border_right != shown_surface.border_right || s.border_top != shown_surface.border_top ||
        s.border_bottom != shown_surface.border_bottom)
        std::fprintf(stderr,
                     "[xbox360] scan-out: surface %08x, pitch %u, %ux%u at (%u, %u), control %08x; viewport at (%u, %u); %s %.4f x %.4f; "
                     "mode %ux%u, borders %u %u %u %u (frame %llu)\n",
                     s.address, s.pitch, s.width, s.height, s.x, s.y, s.control, s.view_x, s.view_y, s.scaled ? "scaled" : "unscaled",
                     s.h_ratio / 16777216.0, s.v_ratio / 16777216.0, s.out_width, s.out_height, s.border_left, s.border_right, s.border_top,
                     s.border_bottom, static_cast<unsigned long long>(frames));
    if (s.address != shown_surface.address) flipped_from = shown_surface.address;
    shown_surface = s;
    // The picture's shape: the source's (its pixels square) where the scaler is on, else the mode's.
    {
        u64 aw = out_w, ah = out_h;
        if (s.scaled && s.h_ratio && s.v_ratio) aw = u64{out_w} * s.h_ratio >> 12, ah = u64{out_h} * s.v_ratio >> 12;
        const u64 g = std::gcd(aw, ah);
        if (g && aw / g <= 0xffff && ah / g <= 0xffff) display.set_physical_aspect(static_cast<u32>(aw / g), static_cast<u32>(ah / g));
    }
    const u64 base = s.address & (RAM_SIZE - 1);
    // The picture: the active area less the borders (none where they leave no picture); black round it.
    u32 pic_x = 0, pic_y = 0, pic_w = out_w, pic_h = out_h;
    if (s.border_left + s.border_right < out_w && s.border_top + s.border_bottom < out_h) {
        pic_x = s.border_left, pic_y = s.border_top;
        pic_w = out_w - s.border_left - s.border_right, pic_h = out_h - s.border_top - s.border_bottom;
    }
    // Composed on the GPU where a renderer is attached (XENOS::present_request), from the renderer's
    // own copy of the surface's memory where it holds one, else RAM's bytes: a frontend that shows
    // the renderer's image takes nothing here; one that wants pixels gets the newest composed
    // picture (free running not waited for: a frame or two behind; else this frame's).
    // XBOX360_CPU_SCAN_OUT=1: drawn from RAM here, as before.
    static const bool cpu_scan = test_env("XBOX360_CPU_SCAN_OUT") != nullptr;
    if (!cpu_scan && xenos_gpu.cp.renderer.present) {
        XENOS::present_request r{};
        picture_request(s, r);
        r.flips = picture_flips, r.flip_at = picture_flip_at;
        // Every picture is a flip's, by one rule (flip_catcher). What the surface shows now is one of: its flip's picture,
        // unchanged (nothing to do); something else in a field that has its picture (the next field's: looked at again then,
        // where no flip has come); a picture of its own made without a flip, the same memory through another colour table or
        // window (a fade): that change is a flip, and its picture kept as a flip's is; or a surface in RAM, whose writes are not
        // followed: composed for the field, not known to be new, so it takes no flip's place.
        bool there = false;
        if (pictures_at_flip()) {
            bool changed = false;
            {
                const std::lock_guard held(swaps_lock);
                for (auto &k : swaps) {
                    if (!k.bytes || k.address != r.address) continue;
                    const bool same = k.r.same_picture(r), current = swap_current(k);
                    there |= same && current;
                    changed |= !same;
                }
            }
            if (flip_catcher::field f{}; !there && xenos_gpu.field_at(rt_machine_at(host_clock.counter()), f)) {
                const std::lock_guard held(catcher_lock);
                there = catcher.has_picture(f);
                if (there) left_to_flip.fetch_add(1, std::memory_order_relaxed);
                else r.due = steady_at(std::max(rt_machine_at(host_clock.counter()), catcher.soft(f)));
            }
            if (!there && changed) {
                flipped(r, false);
                const std::lock_guard held(swaps_lock);
                for (auto &k : swaps)
                    if (k.bytes && k.address == r.address) {
                        const bool current = swap_current(k);
                        k.r = r;
                        r.ticket = k.ticket = current ? ++tickets : 0;
                    }
                shown_changed.fetch_add(1, std::memory_order_relaxed);
            } else if (!there) shown_from_ram.fetch_add(1, std::memory_order_relaxed);
        }
        // (Where the renderer is so far behind that it has no room for another picture, the last one stays shown. Drawn from RAM
        // instead until 2026-12-27, the kept resolve waited for with every batch before it: Just Cause 2's opening stood still
        // for 230-280 ms at its cuts. So still on a fixed clock, where each frame's own picture is what counts.)
        const auto made = there ? XENOS::present_result::queued : xenos_gpu.cp.renderer.present(xenos_gpu.cp.renderer.context, r);
        if (made == XENOS::present_result::queued || (made == XENOS::present_result::full && free_running.load(std::memory_order_acquire))) {
            if (!frontend_shows_renderer_display.load(std::memory_order_relaxed))
                xenos_gpu.cp.renderer.take_picture(xenos_gpu.cp.renderer.context, out, MAX_PICTURE_WIDTH, out_w, out_h,
                                                   !free_running.load(std::memory_order_acquire));
            return;
        }
    }
    // From RAM here: a resolve kept on the GPU there put in first.
    settle_kept(static_cast<u32>(base), static_cast<u32>(std::min<u64>(u64{(s.pitch + 31) & ~31u} * ((s.y + s.height + 31) & ~31u) * 4, RAM_SIZE)));
    u32 *const picture = out + static_cast<size_t>(pic_y) * MAX_PICTURE_WIDTH + pic_x;
    // The source: the window from the viewport's start to its end.
    const u32 src_x = s.view_x, src_y = s.view_y;
    const u32 avail_w = s.width > src_x ? s.width - src_x : 0, avail_h = s.height > src_y ? s.height - src_y : 0;
    if (!avail_w || !avail_h) return;
    // Each pixel through the display's lookup table (xbox360_gpu.h core::lut), 10 bits to 8.
    std::array<u32, GPU::core::LUT_ENTRIES> lut{};
    xenos_gpu.lut_copy(lut);
    std::array<u8, 3 * GPU::core::LUT_ENTRIES> lut8{};
    for (u32 n = 0; n < GPU::core::LUT_ENTRIES; ++n)
        for (u32 c = 0; c < 3; ++c) lut8[3 * n + c] = static_cast<u8>((((lut[n] >> (20 - 10 * c)) & 1023) * 255 + 511) / 1023);
    // ARGB2101010: each 10-bit value between its two entries.
    std::vector<u8> lut10;
    if (scan_format == 1) {
        lut10.resize(3 * 1024);
        for (u32 v = 0; v < 1024; ++v)
            for (u32 c = 0; c < 3; ++c) {
                const u32 i = v >> 2, j = std::min<u32>(i + 1, GPU::core::LUT_ENTRIES - 1), f = v & 3;
                const u32 a = (lut[i] >> (20 - 10 * c)) & 1023, b = (lut[j] >> (20 - 10 * c)) & 1023;
                lut10[3 * v + c] = static_cast<u8>(((a * (4 - f) + b * f) * 255 + 2046) / 4092);
            }
    }
    const auto pixel = [this, base, &s, &lut8, &lut10](u32 x, u32 y) -> u32 {
        const u64 at = base + 4ull * XENOS::tiled_offset_2d(s.x + x, s.y + y, s.pitch, 2);
        if (at + 4 > RAM_SIZE) return 0xff000000u;
        const u8 *p = ram + at;
        if (!lut10.empty()) {
            const u32 w = u32{p[0]} | u32{p[1]} << 8 | u32{p[2]} << 16 | u32{p[3]} << 24;
            return 0xff000000u | u32{lut10[3 * ((w >> 20) & 1023)]} << 16 | u32{lut10[3 * ((w >> 10) & 1023) + 1]} << 8 | lut10[3 * (w & 1023) + 2];
        }
        return 0xff000000u | u32{lut8[3 * p[2]]} << 16 | u32{lut8[3 * p[1] + 1]} << 8 | lut8[3 * p[0] + 2];
    };
    std::vector<std::function<void()>> jobs;
    if (!s.scaled || !s.h_ratio || !s.v_ratio) {
        // 1:1 from the viewport's start.
        const u32 width = std::min(pic_w, avail_w), height = std::min(pic_h, avail_h);
        for (u32 y = 0; y < height; y += 48)
            jobs.push_back([&, y] {
                for (u32 r = y; r < std::min(y + 48, height); ++r)
                    for (u32 x = 0; x < width; ++x) picture[static_cast<size_t>(r) * MAX_PICTURE_WIDTH + x] = pixel(src_x + x, src_y + r);
            });
        run_shared(std::move(jobs));
        return;
    }
    // Scaled: the source the taps reach, read once; then across, then down.
    const std::vector<taps> across = scale_axis(pic_w, avail_w, s.h_ratio), down = scale_axis(pic_h, avail_h, s.v_ratio);
    const u32 used_w = std::min(avail_w, across.back().first + static_cast<u32>(across.back().weight.size()));
    const u32 used_h = std::min(avail_h, down.back().first + static_cast<u32>(down.back().weight.size()));
    scan_source.resize(static_cast<size_t>(used_w) * used_h);
    scan_across.resize(static_cast<size_t>(pic_w) * used_h * 3);
    for (u32 y = 0; y < used_h; y += 48)
        jobs.push_back([&, y] {
            for (u32 r = y; r < std::min(y + 48, used_h); ++r) {
                u32 *row = scan_source.data() + static_cast<size_t>(r) * used_w;
                for (u32 x = 0; x < used_w; ++x) row[x] = pixel(src_x + x, src_y + r);
                float *to = scan_across.data() + static_cast<size_t>(r) * pic_w * 3;
                for (u32 o = 0; o < pic_w; ++o) {
                    const taps &t = across[o];
                    float c[3]{};
                    for (size_t k = 0; k < t.weight.size(); ++k) {
                        const u32 v = row[std::min<u32>(t.first + static_cast<u32>(k), used_w - 1)];
                        c[0] += t.weight[k] * static_cast<float>((v >> 16) & 255);
                        c[1] += t.weight[k] * static_cast<float>((v >> 8) & 255);
                        c[2] += t.weight[k] * static_cast<float>(v & 255);
                    }
                    to[3 * o] = c[0], to[3 * o + 1] = c[1], to[3 * o + 2] = c[2];
                }
            }
        });
    run_shared(std::move(jobs));
    jobs.clear();
    for (u32 y = 0; y < pic_h; y += 48)
        jobs.push_back([&, y] {
            for (u32 o = y; o < std::min(y + 48, pic_h); ++o) {
                const taps &t = down[o];
                u32 *row = picture + static_cast<size_t>(o) * MAX_PICTURE_WIDTH;
                for (u32 x = 0; x < pic_w; ++x) {
                    float c[3]{};
                    for (size_t k = 0; k < t.weight.size(); ++k) {
                        const float *from = scan_across.data() + (static_cast<size_t>(std::min<u32>(t.first + static_cast<u32>(k), used_h - 1)) * pic_w + x) * 3;
                        c[0] += t.weight[k] * from[0], c[1] += t.weight[k] * from[1], c[2] += t.weight[k] * from[2];
                    }
                    const auto byte = [](float v) { return static_cast<u32>(std::clamp(v + 0.5f, 0.0f, 255.0f)); };
                    row[x] = 0xff000000u | byte(c[0]) << 16 | byte(c[1]) << 8 | byte(c[2]);
                }
            }
        });
    run_shared(std::move(jobs));
}
