#include "../xbox_bus.h"
#include "helpers/stall_watch.h"
#include <algorithm>
#include <bit>
#include <chrono>
#include <cstdio>

namespace XBOX {
void core::advance_gpu(u64 now) {
#if defined(XBOX_DIAG)
    note_pull_stall(now);
#endif
    if (pull_job_busy()) {
        pull_job_serve();
        {
            const jsm::stall::scope timed("the pull job's end, the CPU's pull after it");
            pull_job_finish();
        }
        if (pull_job_busy()) {
            const jsm::stall::scope timed("waiting for the pull job");
            if (!gpu_vblank_at || gpu_vblank_at <= now || (gpu_scanout_at && gpu_scanout_at <= now) ||
                (catcher_start_due && catcher_start_due <= now) || (catcher_half_at && catcher_half_at <= now))
                pull_job_wait(~1u);
            else if (gpu_renderer_poll_at && gpu_renderer_poll_at <= now) pull_job_wait(~2u);
            else {
                gpu.ptimer.advance(now, gpu.timer_clock_hz(), timing_hz);
                lpc.set_device_irq(irq_source::gpu, gpu.irq());
                return;
            }
        }
    }
    gpu.ptimer.advance(now, gpu.timer_clock_hz(), timing_hz);
    // Masking does not stop the vblank latch.
    if (!gpu_vblank_at) gpu_vblank_at = vblank_steps.next();
    const bool sealed = dynamic.enabled && gpu.renderer_displays();
    bool vblanked = false;
    const u64 counter_now = dynamic.enabled && gpu_vblank_at <= now ? dynamic.host.counter() : 0;
    u64 vblank_due = 0;
    while (gpu_vblank_at <= now) {
        if (sealed && gpu.host.scanout_catcher) {
            const u64 blank = vertical_blank_cycles();
            catcher_armed = true;
            catcher_caught = false;
            catcher_pending = false;
            catcher_status();
            catcher_scanout_at = catcher_start_due = gpu_vblank_at + blank + catcher_buffer;
            catcher_half_at = gpu_vblank_at + blank + (frame_length() - blank) / 2;
            // The fields' grid for the window: each field's scheduled time, whatever stamp its picture carries (a
            // late flip's own time, halfway's).
            if (gpu.host.renderer.field_due)
                gpu.host.renderer.field_due->store(catcher_host_ns(catcher_scanout_at), std::memory_order_relaxed);
        } else if (sealed) {
            const u64 blank = vertical_blank_cycles();
            gpu_scanout_at = gpu_vblank_at + blank +
                             static_cast<u64>(static_cast<double>(frame_length() - blank) * test_capture_fraction) +
                             timing_hz / 1'000'000 * test_capture_us;
        }
        if (counter_now) {
            const u64 due = dynamic.clock.counter_at(gpu_vblank_at), late = counter_now > due ? counter_now - due : 0;
            vblank_due = due;
            const u64 quarter = std::max<u64>(1, dynamic.host.counter_hz / 4000);
            u32 bucket = 0;
            for (u64 edge = quarter; bucket < 8 && late >= edge; edge *= 2) ++bucket;
            dynamic.vblank_late[bucket]++;
            dynamic.vblank_late_max = std::max(dynamic.vblank_late_max, late);
        }
        if (gpu.title_paces_flips) keep_title_flip_interval();
        gpu.vblank(!sealed);
        vblanked = true;
        gpu_vblank_at += vblank_steps.next();
    }
    if (vblank_due) hold_vblank_phase(vblank_due);
    if (gpu_pull_due && gpu_pull_due <= now) { // TEMP
        gpu_pull_due = 0;
        deferred_at_due++;
        deferred_missed++;
        gpu.take_deferred_pull();
    }
    if (gpu.present_waiting && !gpu.present_go) {
        if (!gpu.present_interval) gpu_present_at = now;
        else if (!gpu_present_at && gpu.vblank_count() >= gpu.present_due) gpu_present_at = now + timing_hz / 960;
    }
    if (gpu_present_at && gpu_present_at <= now) {
        gpu_present_at = 0;
        if (gpu.present_waiting) {
            gpu.present_go = true;
            const jsm::stall::scope timed("the CPU's pull, a limited Present let go");
            pull_for_cpu_then_job();
        }
    }
    if (!sealed || !gpu.host.scanout_catcher) {
        // The catcher off (the fixed clock, its renderer gone): nothing of it stays due.
        catcher_disarm();
    } else {
        // Scanout starts: no flip this field, but the front buffer changed since the last picture (while disarmed).
        if (catcher_start_due && catcher_start_due <= now) {
            catcher_start_due = 0;
            if (catcher_armed && catcher_pending) {
                catcher_pending = false;
                catcher_take(catcher_scanout_at);
            } else if (catcher_armed && !catcher_caught && gpu.scanout_starts != catcher_taken_flips) {
                ++catcher_counts[1];
                catcher_caught = true;
                catcher_take(catcher_scanout_at);
            }
        }
        // Halfway: nothing caught, the picture there (unchanged publishes nothing); the catcher disarms.
        if (catcher_half_at && catcher_half_at <= now) {
            const u64 at = catcher_half_at;
            catcher_half_at = 0;
            if (catcher_armed) {
                catcher_armed = false;
                if (!catcher_caught) {
                    if (gpu.scanout_starts != catcher_taken_flips) ++catcher_counts[2];
                    catcher_take(at);
                }
            }
        }
    }
    // Real time takes the picture as scanout starts: the front buffer as the vblank's handler left it.
    bool scanning = false;
    if (gpu_scanout_at && gpu_scanout_at <= now) {
        scanning = sealed;
        if (scanning && vblanked) ++late_captures;
        if (scanning && vblanked && !(late_captures & (late_captures - 1)))
            std::fprintf(stderr, "[xbox-video] %llu pictures taken as the emulation caught up a vblank late, before the "
                                 "game's vblank handler ran (each shows a frame late)\n",
                         static_cast<unsigned long long>(late_captures));
        if (scanning && gpu.host.renderer.seal_due) {
            const u64 counter = dynamic.host.counter(), due = dynamic.clock.counter_at(gpu_scanout_at);
            const i64 now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count();
            const i64 behind = static_cast<i64>(static_cast<__int128>(static_cast<i64>(counter) - static_cast<i64>(due)) *
                                                1'000'000'000 / static_cast<i64>(dynamic.host.counter_hz));
            gpu.host.renderer.seal_due->store(static_cast<u64>(std::max<i64>(now_ns - behind, 1)), std::memory_order_relaxed);
        }
        gpu_scanout_at = 0;
    }
    if (sealed && (scanning || gpu.display_due())) {
        const jsm::stall::scope timed("display seal");
        gpu.seal_display(scanned_geometry());
    }
    if (gpu_renderer_poll_at && (gpu_renderer_poll_at <= now || gpu.renderer_wake_due())) {
        gpu_renderer_poll_at = 0;
        gpu.renderer_wake_job = 0;
        {
            const jsm::stall::scope timed("renderer completions");
            gpu.advance_renderer();
        }
        {
            const jsm::stall::scope timed("the CPU's pull after a renderer look");
            pull_for_cpu_then_job(); // gpu.pfifo_pull() without a job
        }
        if (gpu.renderer_waiting()) {
            const jsm::stall::scope timed("waiting for the renderer");
            gpu.port.renderer_wait(this);
        }
    }
    if (pull_job.resume && !pull_job_busy()) {
        pull_job.resume = false;
        const jsm::stall::scope timed("the CPU's pull, the job resumed");
        pull_for_cpu_then_job();
    }
    lpc.set_device_irq(irq_source::gpu, gpu.irq());
}

// The lines past the last shown: 45 of 525 for the SD modes and 480p, 30 of 750 for 720p.
u64 core::vertical_blank_cycles() const {
    const auto &fp = gpu.fp;
    const bool programmed = fp.vdisplay_end && fp.vtotal > fp.vdisplay_end && fp.vtotal < 0x1000;
    const u32 lines = programmed ? fp.vtotal + 1 : 525, visible = programmed ? fp.vdisplay_end + 1 : 480;
    return static_cast<u64>(static_cast<unsigned __int128>(frame_length()) * (lines - visible) / lines);
}

u64 core::catcher_host_ns(u64 at) const {
    const u64 counter = dynamic.host.counter(), due = dynamic.clock.counter_at(at);
    const i64 now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    const i64 behind = static_cast<i64>(static_cast<__int128>(static_cast<i64>(counter) - static_cast<i64>(due)) *
                                        1'000'000'000 / static_cast<i64>(dynamic.host.counter_hz));
    return static_cast<u64>(std::max<i64>(now_ns - behind, 1));
}

void core::catcher_take(u64 at) {
    if (gpu.host.renderer.seal_due) gpu.host.renderer.seal_due->store(catcher_host_ns(at), std::memory_order_relaxed);
    catcher_taken_flips = gpu.scanout_starts;
    const jsm::stall::scope timed("display seal");
    gpu.seal_display(scanned_geometry());
}

void core::catcher_disarm() {
    catcher_start_due = catcher_half_at = 0;
    catcher_armed = catcher_caught = catcher_pending = false;
}

void core::catcher_status() {
    if (!catcher_announced) {
        catcher_announced = true;
        std::fprintf(stderr, "[xbox-video] scanout catcher on: each picture is taken as the game flips to it and shown at "
                             "the scheduled start of the field it belongs to%s\n",
                     catcher_vrr ? " (variable refresh: a flip the game makes off the vblank shows at once)" : "");
    }
    if (gpu_vblank_at < catcher_logged_at + 10 * timing_hz) return;
    catcher_logged_at = gpu_vblank_at;
    if (std::equal(std::begin(catcher_counts), std::end(catcher_counts), std::begin(catcher_logged)) &&
        catcher_buffer == catcher_logged_buffer)
        return;
    std::fprintf(stderr, "[xbox-video] pictures taken at the flip %llu (late for their field %llu), a change made after "
                         "halfway %llu, changed at halfway %llu, flips superseded before their time %llu%s; buffer %.0f ms, soft deadline "
                         "reset %llu\n",
                 static_cast<unsigned long long>(catcher_counts[0]), static_cast<unsigned long long>(catcher_counts[3]),
                 static_cast<unsigned long long>(catcher_counts[1]), static_cast<unsigned long long>(catcher_counts[2]),
                 static_cast<unsigned long long>(catcher_counts[4]), catcher_vrr ? ", off-vblank flips shown at once" : "",
                 double(catcher_buffer) / double(timing_hz / 1000), static_cast<unsigned long long>(catcher_resets));
    std::copy(std::begin(catcher_counts), std::end(catcher_counts), std::begin(catcher_logged));
    catcher_logged_buffer = catcher_buffer;
}

void core::catch_flip() {
    if (!gpu.host.scanout_catcher || !dynamic.enabled || !gpu.renderer_displays()) return;
    const u64 board_now = now(), ms = timing_hz / 1000;
    const bool handler = (gpu.pcrtc.pending & NVxx::regs::pcrtc_vblank) != 0;
    catcher_handler_bits = catcher_handler_bits << 1 | (handler ? 1 : 0);
    if (catcher_handler_seen < 64) ++catcher_handler_seen;
    // A game whose flips stopped coming mostly from its vblank handler (unsynced play after synced films) gains
    // nothing from a pushed-back soft deadline: it returns to the start of scanout. The handler share must fall below
    // half to reset and rise above three quarters to grow, so a game near either does not move the deadline to and fro.
    const u32 handler_flips = static_cast<u32>(std::popcount(catcher_handler_bits));
    if (catcher_buffer && catcher_handler_seen >= 32 && 2 * handler_flips < catcher_handler_seen) {
        catcher_buffer = 0;
        ++catcher_resets;
        std::fprintf(stderr, "[xbox-video] the game's flips no longer come from its vblank handler: soft deadline back to "
                             "the start of scanout\n");
    }
    const auto stop_pull_job = [&] {
        if (pull_job_busy()) {
            pull_job_serve();
            pull_job_finish();
            if (pull_job_busy()) pull_job_wait(~1u);
        }
    };
    // A variable refresh display follows a flip the vblank's handler did not make: shown at once, stamped now.
    if (catcher_vrr && !handler) {
        stop_pull_job();
        ++catcher_counts[6];
        catcher_take(board_now);
        return;
    }
    if (!catcher_armed) return;
    // Before the scheduled time: the field's picture. A second flip before it is composed there instead (the last
    // wins, one compose a field however fast the game flips).
    if (board_now <= catcher_scanout_at) {
        if (catcher_caught) {
            catcher_pending = true;
            ++catcher_counts[4];
            return;
        }
    } else if (catcher_caught) {
        return; // the field has its picture: this one is the next field's (settled at its scheduled time)
    }
    // The render commands the seal takes are the pull job's: it stops first, as at a vblank.
    stop_pull_job();
    ++catcher_counts[0];
    catcher_caught = true;
    if (board_now > catcher_scanout_at) {
        // Scanout started with nothing; this flip shows at once. A late flip of the vblank's handler (its interrupt
        // not yet taken) pushes the soft deadline back, if another came within 60 fields (once may be an unsynced flip
        // by chance) and most of the game's flips come from its handler. The test misses handler flips made after
        // the handler acknowledged the interrupt (DOA2U makes a few); those before the hard deadline are still their
        // field's picture.
        ++catcher_counts[3];
        const bool synced = catcher_handler_seen >= 32 && 4 * handler_flips > 3 * catcher_handler_seen;
        if (handler && synced) {
            ++catcher_counts[5];
            const u64 field = gpu.vblank_count();
            if (catcher_late_handler_field && field - catcher_late_handler_field <= 60) {
                catcher_buffer += ms;
                std::fprintf(stderr, "[xbox-video] the game's flips come %.2f ms after scanout starts: its pictures are now "
                                     "taken %.0f ms after it\n",
                             double(board_now - catcher_scanout_at) / double(ms), double(catcher_buffer) / double(ms));
            }
            catcher_late_handler_field = field;
        }
    }
    catcher_take(std::max(catcher_scanout_at, board_now));
}

u64 core::gpu_deadline() const {
    const u64 ptimer = gpu.ptimer.deadline(gpu.timer_clock_hz(), timing_hz);
    u64 due = std::min(ptimer, gpu_vblank_at ? gpu_vblank_at : frame_cycles);
    if (gpu_scanout_at) due = std::min(due, gpu_scanout_at);
    if (catcher_start_due) due = std::min(due, catcher_start_due);
    if (catcher_half_at) due = std::min(due, catcher_half_at);
    if (gpu_pull_due) due = std::min(due, gpu_pull_due); // TEMP
    if (gpu_present_at) due = std::min(due, gpu_present_at);
    // A job the CPU's access stopped goes back at once. Left to the next device event, a CPU spinning on a fence in
    // RAM (Conker's IsBusy, about 40 traps' stops a frame's worth) touched no device, and the pull it waits on sat stopped.
    if (pull_job.resume && !pull_job_busy()) return std::min(due, master_cycles);
    // And a job that has ended is taken at once: its wake only stops the CPU if something is due. Half of Conker's
    // heavy scene went by with the job done and untaken, the CPU spinning on a fence behind it (21 flips against 30).
    if (pull_job.on && pull_job.state.load(std::memory_order_acquire) == 3) return std::min(due, master_cycles);
    if (gpu_renderer_poll_at && !pull_job_busy() && gpu.renderer_wake_due()) return std::min(due, master_cycles);
    return gpu_renderer_poll_at ? std::min(due, gpu_renderer_poll_at) : due;
}

bool core::recompute_pending_cpu() {
    const auto &host = gpu.host;
    u64 begin = ~static_cast<u64>(0), end = 0;
    const auto span = [&](u64 from, u64 to) {
        if (from < to) {
            begin = std::min(begin, from);
            end = std::max(end, to);
        }
    };
    span(host.store_begin, host.store_end);
    span(host.recorded_writes.begin, host.recorded_writes.end);
    span(host.recorded_reads.begin, host.recorded_reads.end);
    span(host.report_pages.begin, host.report_pages.end);
    const auto &dsps = apu_host.dsps;
    span(dsps.trapped.begin, dsps.trapped.end);
    const size_t words = static_cast<size_t>((static_cast<u64>(gpu.memory_size) + (static_cast<u64>(64) << 12) - 1) >> 18);
    pending_cpu_previous = pending_cpu_pages;
    if (pending_cpu_previous.size() != words) pending_cpu_previous.assign(words, 0);
    pending_cpu_pages.assign(words, 0);
    if (begin >= end) {
        pending_cpu_begin = pending_cpu_end = 0;
        pending_read_pages.assign(words, 0);
        pending_read_begin = pending_read_end = 0;
        return false;
    }
    const auto merge = [&](const std::vector<u64> &bits, u64 from, u64 to) {
        if (from >= to) return;
        if (bits.empty()) {
            const u64 last = std::min<u64>((to - 1) >> 12, words * 64 - 1);
            for (u64 page = from >> 12; page <= last; ++page) pending_cpu_pages[page >> 6] |= static_cast<u64>(1) << (page & 63);
            return;
        }
        for (size_t n = 0; n < std::min(words, bits.size()); ++n) pending_cpu_pages[n] |= bits[n];
    };
    merge(host.store_pages, host.store_begin, host.store_end);
    merge(host.recorded_writes.bits, host.recorded_writes.begin, host.recorded_writes.end);
    merge(host.report_pages.bits, host.report_pages.begin, host.report_pages.end);
    merge(dsps.trapped.bits, dsps.trapped.begin, dsps.trapped.end);
    pending_read_previous.swap(pending_read_pages);
    if (pending_read_previous.size() != words) pending_read_previous.assign(words, 0);
    pending_read_pages = pending_cpu_pages;
    {
        u64 read_begin = ~static_cast<u64>(0), read_end = 0;
        const auto read_span = [&](u64 from, u64 to) {
            if (from < to) {
                read_begin = std::min(read_begin, from);
                read_end = std::max(read_end, to);
            }
        };
        read_span(host.store_begin, host.store_end);
        read_span(host.recorded_writes.begin, host.recorded_writes.end);
        read_span(host.report_pages.begin, host.report_pages.end);
        read_span(dsps.trapped.begin, dsps.trapped.end);
        pending_read_begin = read_begin < read_end ? static_cast<u32>(std::min<u64>(read_begin, 0xffffffffu)) : 0;
        pending_read_end = read_begin < read_end ? static_cast<u32>(std::min<u64>(read_end, 0xffffffffu)) : 0;
    }
    merge(host.recorded_reads.bits, host.recorded_reads.begin, host.recorded_reads.end);
    pending_cpu_begin = static_cast<u32>(std::min<u64>(begin, 0xffffffffu));
    pending_cpu_end = static_cast<u32>(std::min<u64>(end, 0xffffffffu));
    pending_cpu_joined.assign(words, 0);
    pending_cpu_joined_writes.assign(words, 0);
    size_t first = words, last = 0;
    for (size_t n = begin >> 18; n < words && n <= (end - 1) >> 18; ++n) {
        const u64 reads = pending_read_pages[n] & ~pending_read_previous[n];
        const u64 writes = pending_cpu_pages[n] & ~pending_cpu_previous[n] & ~pending_read_pages[n];
        if (!(reads | writes)) continue;
        pending_cpu_joined[n] = reads;
        pending_cpu_joined_writes[n] = writes;
        first = std::min(first, n);
        last = n;
    }
    if (first == words) return false;
    pending_joined_begin = static_cast<u32>(first << 18);
    pending_joined_end = static_cast<u32>(std::min<u64>(static_cast<u64>(last + 1) << 18, 0xffffffffu));
    return true;
}

u32 core::store_beside_reads(u32 physical, bool faulted) {
    const u32 page = physical >> 12;
    // (Pending for a read as well: something is drawn or stored there, and the page is settled as a whole.)
    if (!beside_stores || pending_read(page << 12, 0x1000u)) return 0;
    // A faulting store's own bytes are looked at here, its width not known: the widest one's. One that comes by the bus
    // is looked at by hand_over_for with its own, and is counted whichever it is: if it reaches what a draw reads, the
    // recording is handed over and the count begins again.
    if (faulted && gpu.host.recorded_reads.touches(physical, static_cast<u64>(physical) + beside_widest)) return 0;
    beside_page &b = beside_pages[page % beside_pages.size()];
    if (b.page != page || b.recording != gpu.host.renderer.handed) b = {page, 0, gpu.host.renderer.handed};
    if (b.stores == beside_stores) return 2;
    ++b.stores;
    return 1;
}

bool core::settle_pending_ram_now(u32 physical, u32 bytes, bool write, NVxx::core::report_access reports,
                                  bool page_fault) {
    dsp_page_touched(physical, bytes);
    pull_job_wait(~3u);
    cpu.clear_wait_mark();
    const u32 beside = write ? store_beside_reads(physical, page_fault) : 0;
    if (beside == 1) {
        // One such store a vblank gives the renderer what is recorded, where that is a fair amount, as every such store
        // gave it before: it draws while the CPU goes on. (Spider-Man 2 has one or two a picture, with 128 to 255 commands
        // recorded, and each of its hand-overs waits 0.3 ms longer without. NASCAR Heat 2002 has fifty a vblank.)
        if (beside_fed_at != gpu_vblank_at && gpu.host.render_commands.size() + gpu.host.merged_draws >= beside_feed) {
            beside_fed_at = gpu_vblank_at;
            gpu.flush_render_commands();
        } else if (page_fault)
            return false; // (the bus access follows, with its own bytes)
    }
    const jsm::stall::scope timed("GPU hand-over (settle, page)", physical >> 12);
    // (A page that has had its stores by the bus: handed over as a whole, and the CPU's from then.)
    gpu.hand_over_for(physical, static_cast<u64>(physical) + bytes, write, page_fault || beside == 2);
    gpu.settle_memory(physical, physical + bytes);
    gpu.settle_reports(physical, static_cast<u64>(physical) + bytes, reports);
    return true;
}
}
